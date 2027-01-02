#include <water/render/WaterRenderFeature.h>

#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/math/Transform.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <water/WaterSnapshot.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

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
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::water;

static_assert(std::is_base_of_v<aurora::IRenderStageContributor, WaterRenderFeature>);

namespace {

    constexpr aurora::SceneExtensionTypeId kWrongSnapshotType =
        aurora::MakeSceneExtensionTypeId("sky::water::BlindWrongSnapshot");

    struct WrongSnapshot final : aurora::SceneExtensionSnapshot<WrongSnapshot, kWrongSnapshotType> {
        uint32_t dummy = 0u;
    };

    class ScopedSlangCompiler {
    public:
        ScopedSlangCompiler() : previous(aurora::ShaderCompilerFactory::Get().GetCompiler())
        {
            aurora::ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~ScopedSlangCompiler()
        {
            aurora::ShaderCompilerFactory::Get().Register(previous);
        }

    private:
        aurora::ShaderCompilerSlang compiler;
        aurora::IShaderCompiler    *previous = nullptr;
    };

    // Mock build context implementing CreatePersistentBuffer/ImportPersistentBuffer via MakePersistentBuffer.
    class WaterStagedBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(WaterStagedBuildContext &o) : owner(o) {}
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

        private:
            WaterStagedBuildContext &owner;
        };

    public:
        WaterStagedBuildContext()
        {
            prepared            = std::make_shared<aurora::PreparedFrame>();
            inputs.prepared     = prepared;
            target.output       = {{0u, 1u}, 1u, {64u, 64u}, aurora::PixelFormat::RGBA16_SFLOAT};
            target.color        = {1u, 0u};
            view.view.output    = {0u, 1u};
            view.view.depthMode = aurora::RenderDepthMode::REVERSE;
            view.view.view      = aurora::RenderIdentityMatrix();
            view.view.projection = aurora::RenderIdentityMatrix();
        }

        aurora::FrameFeaturePrepareContext &AsPrepareContext() noexcept
        {
            return prepareAdapter;
        }

        void BeginFrame(uint64_t seq, uint64_t graph)
        {
            prepared->packetSequence = seq;
            graphId                  = graph;
            framePersistentCreates   = 0u;
            framePersistentImports   = 0u;
            framePersistentCopies    = 0u;
            frameUploadCalls         = 0u;
            rasterPasses.clear();
            computePasses.clear();
            clearPasses.clear();
        }

        void NotifyFrameCommitted()
        {
            for (const uint32_t id : pendingCopiedBuffers) {
                committedBuffers.insert(id);
            }
            pendingCopiedBuffers.clear();
        }

        void NotifyFrameDiscarded()
        {
            pendingCopiedBuffers.clear();
        }

        uint64_t GetGraphId() const noexcept override
        {
            return graphId;
        }

        aurora::BackendCapabilities GetBackendCapabilities() const noexcept override
        {
            return caps;
        }

        std::optional<aurora::Image::Descriptor> GetImageDescriptor(aurora::GraphImageHandle image) const noexcept override
        {
            if (const auto it = imageDescs.find(image.index); it != imageDescs.end()) {
                return it->second;
            }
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

        std::optional<aurora::GraphImageHandle> ResolveImage(const aurora::RenderResourceKey &) const override
        {
            return {};
        }

        std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
        {
            auto        table = std::make_shared<aurora::ShaderParameterTable>();
            std::string error;
            if (!aurora::BuildShaderParameterTable(data.reflection, 1, {}, *table, error)) {
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, std::move(error)};
            }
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
            return aurora::SamplerHandle{nextHandle++, 1u};
        }

        std::variant<aurora::FrameError, aurora::RasterBufferRange>
        Upload(std::span<const std::byte> bytes, aurora::BufferUsageFlags, uint64_t = 0u) override
        {
            ++frameUploadCalls;
            return aurora::RasterBufferRange{{graphId, nextHandle++}, 0u, bytes.size()};
        }

        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, aurora::ShaderResourceType) override
        {
            return aurora::RasterUniformBinding{set, binding, {{graphId, nextHandle++}, 0u, bytes.size()}, 0u};
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED, "Compute meshlet buffers disabled in mock"};
        }

        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &desc) override
        {
            const aurora::GraphImageHandle handle{graphId, nextHandle++};
            imageDescs[handle.index] = desc;
            transientImages.insert(handle.index);
            return handle;
        }

        std::variant<aurora::FrameError, aurora::FramePersistentBuffer>
        CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
        {
            ++framePersistentCreates;
            const aurora::BufferHandle handle{nextBufferId++, 1u};
            return MakePersistentBuffer(handle, desc);
        }

        std::variant<aurora::FrameError, aurora::FrameImportedBuffer>
        ImportPersistentBuffer(const aurora::FramePersistentBuffer &buffer, aurora::CopyBufferState) override
        {
            if (!buffer.IsValid()) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Invalid persistent buffer"};
            }
            ++framePersistentImports;
            const aurora::GraphBufferHandle gh{graphId, nextHandle++};
            graphToPersistent[gh.index] = buffer.GetHandle().index;
            const bool initialized      = committedBuffers.contains(buffer.GetHandle().index);
            return aurora::FrameImportedBuffer{gh, initialized};
        }

        aurora::FrameOperationResult Copy(aurora::BufferCopyPass pass) override
        {
            if (const auto it = graphToPersistent.find(pass.destination.index); it != graphToPersistent.end()) {
                ++framePersistentCopies;
                pendingCopiedBuffers.insert(it->second);
            }
            return aurora::FrameOperationComplete{};
        }

        aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override
        {
            return aurora::FrameOperationComplete{};
        }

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

        aurora::FrameOperationResult Export(aurora::GraphBufferExport) override
        {
            return aurora::FrameOperationComplete{};
        }

        aurora::FrameOperationResult Export(aurora::GraphImageHandle) override
        {
            return aurora::FrameOperationComplete{};
        }

        PrepareAdapter                                                              prepareAdapter{*this};
        aurora::RendererInfo                                                        info{aurora::API::VULKAN, 2u, 1u, 1u};
        aurora::BackendCapabilities                                                 caps;
        std::shared_ptr<aurora::PreparedFrame>                                      prepared;
        aurora::FrameBuildInputs                                                    inputs;
        aurora::FrameRenderTarget                                                   target;
        aurora::PreparedViewData                                                    view;
        uint64_t                                                                    graphId                = 1u;
        uint32_t                                                                    nextHandle             = 10u;
        uint32_t                                                                    nextBufferId           = 1000u;
        uint32_t                                                                    framePersistentCreates = 0u;
        uint32_t                                                                    framePersistentImports = 0u;
        uint32_t                                                                    framePersistentCopies  = 0u;
        uint32_t                                                                    frameUploadCalls       = 0u;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>     shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>> shaderTables;
        std::unordered_map<uint32_t, aurora::Image::Descriptor>                     imageDescs;
        std::unordered_set<uint32_t>                                                transientImages;
        std::unordered_map<uint32_t, uint32_t>                                      graphToPersistent;
        std::unordered_set<uint32_t>                                                pendingCopiedBuffers;
        std::unordered_set<uint32_t>                                                committedBuffers;
        std::vector<aurora::FrameRasterPass>                                        rasterPasses;
        std::vector<aurora::FrameComputePass>                                       computePasses;
        std::vector<aurora::ClearImagePass>                                         clearPasses;
    };

    std::shared_ptr<const WaterMeshPatch> MakeCustomTrianglePatch()
    {
        auto patch = std::make_shared<WaterMeshPatch>();
        patch->vertices = {
            {{0.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}},
            {{6.f, 0.f, 0.f, 1.f}, {0.f, 1.f, 0.f, 0.f}},
            {{0.f, 0.f, 6.f, 0.f}, {0.f, 1.f, 0.f, 1.f}},
        };
        patch->indices = {0u, 1u, 2u};
        return patch;
    }

    WaterRenderFrame MakeFourBodyAnomalyFrame(Uuid &outRiverMeshUuid, Uuid &outRiverFlowUuid)
    {
        OceanBodyParams oceanParams;
        oceanParams.seaLevel           = 1.25f;
        oceanParams.fft.enabled        = true;
        oceanParams.fft.fetchMeters    = 60000.f;
        oceanParams.fft.amplitudeScale = 1.35f;
        oceanParams.fft.cascadeLengths = {{410.f, 82.f, 15.f}};

        OceanWhirlpoolFeature wp1;
        wp1.enabled     = true;
        wp1.mode        = WhirlpoolMode::POLAR_FUNNEL;
        wp1.centerXZ    = {0.f, 0.f};
        wp1.outerRadius = 28.f;
        wp1.coreRadius  = 3.5f;

        OceanWhirlpoolFeature wp2;
        wp2.enabled     = true;
        wp2.mode        = WhirlpoolMode::POLAR_FUNNEL;
        wp2.centerXZ    = {120.f, 0.f};
        wp2.outerRadius = 26.f;
        wp2.coreRadius  = 3.f;
        oceanParams.whirlpools = {wp1, wp2};

        OceanBreakingWaveFeature bw;
        bw.enabled     = true;
        bw.mode        = BreakingWaveMode::PLUNGING_RIBBON;
        bw.centerXZ    = {-80.f, 40.f};
        bw.directionXZ = {1.f, 0.f};
        bw.waveHeight  = 4.2f;
        oceanParams.breakingWaves = {bw};

        OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 2u, 8u, 2.0f, true}));

        outRiverMeshUuid = Uuid::Create();
        outRiverFlowUuid = Uuid::Create();
        RiverBodyParams riverParams;
        riverParams.surfaceElevation = 3.5f;
        riverParams.flowVelocity     = {2.5f, 0.f};
        riverParams.flowMapAsset     = outRiverFlowUuid;
        riverParams.flowMapStrength  = 0.75f;
        riverParams.flowUvScale      = 1.75f;
        riverParams.customMeshAsset  = outRiverMeshUuid;
        RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                             std::make_unique<CustomMeshGeometry>(CustomMeshSettings{outRiverMeshUuid, SimpleMeshSettings{4u, 4u, false}}));

        LakeBodyParams lakeParams;
        lakeParams.surfaceElevation = 8.f;
        LakeWaterBody lake(Uuid::Create(), lakeParams, std::make_unique<WaveParticleSimulator>(),
                           std::make_unique<SimpleMeshGeometry>(SimpleMeshSettings{4u, 4u, false}));

        WaterfallBodyParams fallParams;
        fallParams.topElevation = 14.f;
        fallParams.dropHeight   = 10.f;
        WaterfallWaterBody waterfall(Uuid::Create(), fallParams, std::make_unique<WaveParticleSimulator>(),
                                     std::make_unique<SimpleMeshGeometry>(SimpleMeshSettings{4u, 4u, false}));

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 6.5;
        snapshot.bodies = {
            ocean.CaptureSurface(),
            river.CaptureSurface(),
            lake.CaptureSurface(),
            waterfall.CaptureSurface(),
        };

        WaterRenderFrame frame;
        EXPECT_FALSE(snapshot.BuildRenderFrame(nullptr, frame).has_value());
        return frame;
    }

    aurora::SceneStageViewContext MakeStageContext(const aurora::PreparedViewData &view)
    {
        aurora::SceneStageViewContext stage{view};
        stage.color            = {1u, 0u};
        stage.depth            = {1u, 1u};
        stage.extent           = {64u, 64u};
        stage.temporalResponse = {1u, 2u};
        stage.reverseDepth     = true;
        stage.primaryLight     = aurora::ResolvePrimaryDirectionalLight(view);
        return stage;
    }

} // namespace

// ---------------------------------------------------------------------------
// 1. WaterFrameSnapshot zero-copy encoding, decoding, and validation
// ---------------------------------------------------------------------------

TEST(DecoupleWaterSnapshotBlindTest, ZeroCopySnapshotRoundTripsAllFourBodyTypesAnomaliesFftAndExtras)
{
    Uuid             riverMeshUuid;
    Uuid             riverFlowUuid;
    WaterRenderFrame frame = MakeFourBodyAnomalyFrame(riverMeshUuid, riverFlowUuid);
    ASSERT_EQ(frame.drawCount, 4u);

    const auto                      customPatch = MakeCustomTrianglePatch();
    constexpr uint64_t              kMeshKey    = UINT64_C(0xCAFEBABE12345678);
    std::vector<WaterEncodedDrawExtras> extras(frame.drawCount);
    uint32_t                        riverIndex = std::numeric_limits<uint32_t>::max();
    for (uint32_t i = 0u; i < frame.drawCount; ++i) {
        if (frame.draws[i].bodyType == WaterBodyType::RIVER) {
            riverIndex                  = i;
            extras[i].flowResourceIndex = 0u;
            extras[i].customMesh        = customPatch;
            extras[i].customMeshKey     = kMeshKey;
        }
    }
    ASSERT_LT(riverIndex, frame.drawCount);

    const auto encoded = EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u}, extras);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    auto payload = std::get<aurora::FrameExtensionPayload>(encoded);

    // Zero-copy snapshot contract: bytes MUST be empty and snapshot MUST carry WATER_FRAME_SNAPSHOT_TYPE.
    EXPECT_EQ(payload.feature, Name("water.surface"));
    EXPECT_TRUE(payload.bytes.empty());
    ASSERT_EQ(payload.outputs.size(), 1u);
    EXPECT_EQ(payload.outputs[0], (aurora::ViewportId{0u, 1u}));
    ASSERT_NE(payload.snapshot, nullptr);
    EXPECT_EQ(payload.snapshot->GetTypeId(), WATER_FRAME_SNAPSHOT_TYPE);

    const auto *typed = aurora::CastExtensionSnapshot<WaterFrameSnapshot>(payload.snapshot);
    ASSERT_NE(typed, nullptr);
    EXPECT_EQ(typed->frame.drawCount, 4u);
    ASSERT_EQ(typed->drawExtras.size(), 4u);
    EXPECT_EQ(typed->drawExtras[riverIndex].customMesh.get(), customPatch.get());
    EXPECT_EQ(typed->drawExtras[riverIndex].customMeshKey, kMeshKey);
    EXPECT_EQ(typed->drawExtras[riverIndex].flowResourceIndex, 0u);

    // Missing flow resource in payload.resources must fail until bound.
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(payload)));

    payload.resources.push_back(aurora::RenderResourceKey{riverFlowUuid, 1u, 1u});
    WaterRenderFeature feature;
    EXPECT_FALSE(feature.Validate(payload).has_value());

    const auto decoded = DecodeWaterRenderFrame(payload);
    ASSERT_TRUE(std::holds_alternative<WaterRenderFrame>(decoded));
    const auto &out = std::get<WaterRenderFrame>(decoded);
    EXPECT_EQ(out.drawCount, 4u);
    EXPECT_DOUBLE_EQ(out.wavePhaseSeconds, 6.5);

    bool sawOcean     = false;
    bool sawRiver     = false;
    bool sawLake      = false;
    bool sawWaterfall = false;
    for (uint32_t i = 0u; i < out.drawCount; ++i) {
        const auto &draw = out.draws[i];
        switch (draw.bodyType) {
        case WaterBodyType::OCEAN:
            sawOcean = true;
            EXPECT_TRUE(draw.fft.enabled);
            EXPECT_FLOAT_EQ(draw.fft.fetchMeters, 60000.f);
            EXPECT_FLOAT_EQ(draw.fft.amplitudeScale, 1.35f);
            EXPECT_FLOAT_EQ(draw.fft.cascadeLengths[0], 410.f);
            EXPECT_EQ(draw.whirlpoolCount, 2u);
            EXPECT_EQ(draw.whirlpools[0].mode, WhirlpoolMode::POLAR_FUNNEL);
            EXPECT_EQ(draw.whirlpools[1].mode, WhirlpoolMode::POLAR_FUNNEL);
            EXPECT_EQ(draw.breakingWaveCount, 1u);
            EXPECT_EQ(draw.breakingWaves[0].mode, BreakingWaveMode::PLUNGING_RIBBON);
            EXPECT_FLOAT_EQ(draw.breakingWaves[0].waveHeight, 4.2f);
            break;
        case WaterBodyType::RIVER:
            sawRiver = true;
            EXPECT_FLOAT_EQ(draw.flowMapStrength, 0.75f);
            EXPECT_FLOAT_EQ(draw.flowUvScale, 1.75f);
            break;
        case WaterBodyType::LAKE:
            sawLake = true;
            break;
        case WaterBodyType::WATERFALL:
            sawWaterfall = true;
            break;
        default:
            ADD_FAILURE() << "Unexpected water body type";
            break;
        }
    }
    EXPECT_TRUE(sawOcean);
    EXPECT_TRUE(sawRiver);
    EXPECT_TRUE(sawLake);
    EXPECT_TRUE(sawWaterfall);
}

TEST(DecoupleWaterSnapshotBlindTest, RejectsTrailingBytesBadEnvelopeWrongSnapshotAndOutOfRangeExtras)
{
    Uuid             riverMeshUuid;
    Uuid             riverFlowUuid;
    WaterRenderFrame frame   = MakeFourBodyAnomalyFrame(riverMeshUuid, riverFlowUuid);
    const auto       encoded = EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto valid = std::get<aurora::FrameExtensionPayload>(encoded);

    WaterRenderFeature feature;

    // Invalid viewport rejected at encode time.
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(frame, aurora::ViewportId{})));

    // Mismatched extras size rejected at encode time.
    std::array<WaterEncodedDrawExtras, 2> wrongExtras{};
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u}, wrongExtras)));

    // Non-empty trailing wire bytes rejected fail-closed.
    {
        auto trailing = valid;
        trailing.bytes.push_back(0xAAu);
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(trailing)));
        EXPECT_TRUE(feature.Validate(trailing).has_value());
    }

    // Wrong feature name rejected.
    {
        auto wrongFeature    = valid;
        wrongFeature.feature = Name("other.surface");
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(wrongFeature)));
        EXPECT_TRUE(feature.Validate(wrongFeature).has_value());
    }

    // Missing snapshot rejected.
    {
        auto noSnap = valid;
        noSnap.snapshot.reset();
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(noSnap)));
        EXPECT_TRUE(feature.Validate(noSnap).has_value());
    }

    // Wrong snapshot type rejected.
    {
        auto wrongSnap     = valid;
        wrongSnap.snapshot = std::make_shared<WrongSnapshot>();
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(wrongSnap)));
        EXPECT_TRUE(feature.Validate(wrongSnap).has_value());
    }

    // Empty outputs and invalid output handle rejected.
    {
        auto emptyOut = valid;
        emptyOut.outputs.clear();
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(emptyOut)));
        EXPECT_TRUE(feature.Validate(emptyOut).has_value());

        auto badOut       = valid;
        badOut.outputs[0] = aurora::ViewportId{};
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(badOut)));
        EXPECT_TRUE(feature.Validate(badOut).has_value());
    }

    // Snapshot with mismatched drawExtras count or out-of-range flowResourceIndex rejected.
    {
        auto snap          = std::make_shared<WaterFrameSnapshot>();
        snap->frame        = frame;
        snap->drawExtras.resize(1u); // mismatch against drawCount == 4
        auto payload       = valid;
        payload.snapshot   = snap;
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(payload)));
        EXPECT_TRUE(feature.Validate(payload).has_value());
    }
    {
        auto snap                        = std::make_shared<WaterFrameSnapshot>();
        snap->frame                      = frame;
        snap->drawExtras.resize(frame.drawCount);
        snap->drawExtras[0].flowResourceIndex = 1u;
        auto payload                     = valid;
        payload.snapshot                 = snap;
        payload.resources.push_back(aurora::RenderResourceKey{Uuid::Create(), 1u, 1u}); // size 1, index 1 out-of-range
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(payload)));
        EXPECT_TRUE(feature.Validate(payload).has_value());
    }
}

TEST(DecoupleWaterSnapshotBlindTest, RejectsInvalidCustomMeshTopologyNanVerticesBadAnomaliesAndOverlappingFunnels)
{
    WaterRenderFeature feature;

    auto makeSingleRiver = []() {
        WaterRenderFrame frame;
        frame.drawCount         = 1u;
        frame.draws[0].bodyType = WaterBodyType::RIVER;
        return frame;
    };

    // Custom mesh validation failures on both Encode and Decode.
    auto checkBadPatch = [&](const std::shared_ptr<WaterMeshPatch> &patch) {
        WaterRenderFrame                      frame = makeSingleRiver();
        std::array<WaterEncodedDrawExtras, 1> extras = {{{std::numeric_limits<uint32_t>::max(), patch, UINT64_C(1)}}};
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u}, extras)));

        auto snap        = std::make_shared<WaterFrameSnapshot>();
        snap->frame      = frame;
        snap->drawExtras = {extras[0]};
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("water.surface");
        payload.outputs  = {{0u, 1u}};
        payload.snapshot = snap;
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(payload)));
        EXPECT_TRUE(feature.Validate(payload).has_value());
    };

    // Empty vertices with indices.
    {
        auto p     = std::make_shared<WaterMeshPatch>();
        p->indices = {0u, 1u, 2u};
        checkBadPatch(p);
    }
    // Vertices with empty indices.
    {
        auto p = std::make_shared<WaterMeshPatch>(*MakeCustomTrianglePatch());
        p->indices.clear();
        checkBadPatch(p);
    }
    // Non-multiple-of-3 indices.
    {
        auto p = std::make_shared<WaterMeshPatch>(*MakeCustomTrianglePatch());
        p->indices.pop_back();
        checkBadPatch(p);
    }
    // Out-of-range index.
    {
        auto p     = std::make_shared<WaterMeshPatch>(*MakeCustomTrianglePatch());
        p->indices = {0u, 1u, 99u};
        checkBadPatch(p);
    }
    // NaN vertex position.
    {
        auto p                        = std::make_shared<WaterMeshPatch>(*MakeCustomTrianglePatch());
        p->vertices[1].positionAndU.x = std::numeric_limits<float>::quiet_NaN();
        checkBadPatch(p);
    }
    // NaN vertex normal.
    {
        auto p                      = std::make_shared<WaterMeshPatch>(*MakeCustomTrianglePatch());
        p->vertices[0].normalAndV.y = std::numeric_limits<float>::quiet_NaN();
        checkBadPatch(p);
    }

    // Invalid whirlpool radii (coreRadius >= outerRadius).
    {
        WaterRenderFrame frame;
        frame.drawCount                       = 1u;
        frame.draws[0].bodyType               = WaterBodyType::OCEAN;
        frame.draws[0].whirlpoolCount         = 1u;
        frame.draws[0].whirlpools[0].enabled  = true;
        frame.draws[0].whirlpools[0].mode     = WhirlpoolMode::POLAR_FUNNEL;
        frame.draws[0].whirlpools[0].outerRadius = 10.f;
        frame.draws[0].whirlpools[0].coreRadius  = 12.f;
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u})));
    }

    // Overlapping POLAR_FUNNEL whirlpools rejected on both Encode and Decode.
    {
        WaterRenderFrame frame;
        frame.drawCount                       = 1u;
        frame.draws[0].bodyType               = WaterBodyType::OCEAN;
        frame.draws[0].whirlpoolCount         = 2u;
        frame.draws[0].whirlpools[0].enabled  = true;
        frame.draws[0].whirlpools[0].mode     = WhirlpoolMode::POLAR_FUNNEL;
        frame.draws[0].whirlpools[0].centerXZ = {0.f, 0.f};
        frame.draws[0].whirlpools[0].outerRadius = 30.f;
        frame.draws[0].whirlpools[0].coreRadius  = 3.f;
        frame.draws[0].whirlpools[1]             = frame.draws[0].whirlpools[0];
        frame.draws[0].whirlpools[1].centerXZ    = {5.f, 0.f};

        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u})));

        auto snap   = std::make_shared<WaterFrameSnapshot>();
        snap->frame = frame;
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("water.surface");
        payload.outputs  = {{0u, 1u}};
        payload.snapshot = snap;
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(payload)));
        EXPECT_TRUE(feature.Validate(payload).has_value());
    }
}

// ---------------------------------------------------------------------------
// 2. WaterRenderFeature pure IRenderStageContributor & discard-safe StagedPersistentBuffer
// ---------------------------------------------------------------------------

TEST(DecoupleWaterContributorBlindTest, ContributorContractMetadata)
{
    WaterRenderFeature feature;
    EXPECT_EQ(feature.GetName(), Name("water.surface"));
    EXPECT_EQ(feature.GetStageMask(), aurora::StageBit(aurora::RenderStage::SKY_AND_MEDIUM));
    EXPECT_EQ(feature.GetOrder(), 75u);
    EXPECT_TRUE(feature.RequiresDepth());
    EXPECT_TRUE(feature.RequiresSampledDepth());
    EXPECT_TRUE(feature.SupportsReverseDepth());
    EXPECT_EQ(feature.GetTemporalResponse(), aurora::SceneTemporalResponse::REACTIVE);
}

TEST(DecoupleWaterContributorBlindTest, StagedPersistentBuffersReuploadAfterDiscardAndSkipAfterCommit)
{
    ScopedSlangCompiler slangGuard;
    NativeFileSystem    bundle{FilePath(WATER_TEST_BUNDLE)};
    auto                loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature      feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    WaterStagedBuildContext ctx;
    const auto              prepRes = feature.OnPrepare(ctx.AsPrepareContext());
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(prepRes))
        << std::get<aurora::FrameError>(prepRes).message;

    Uuid             riverMeshUuid;
    Uuid             riverFlowUuid;
    WaterRenderFrame frame = MakeFourBodyAnomalyFrame(riverMeshUuid, riverFlowUuid);
    frame.compositeShading.debugView = WaterDebugView::WATER_DEPTH;

    const auto encoded = EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    const auto stage = MakeStageContext(ctx.view);

    // Frame 1: allocates persistent buffers and records initial Upload+Copy.
    ctx.BeginFrame(1u, 1u);
    const auto f1Res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(f1Res))
        << std::get<aurora::FrameError>(f1Res).message;
    const uint32_t frame1Creates = ctx.framePersistentCreates;
    const uint32_t frame1Copies  = ctx.framePersistentCopies;
    EXPECT_GT(frame1Creates, 0u);
    EXPECT_GT(frame1Copies, 0u);
    EXPECT_GE(ctx.rasterPasses.size(), 2u);

    // Discard Frame 1 BEFORE GPU commit.
    feature.OnFrameDiscarded(1u);
    ctx.NotifyFrameDiscarded();

    // Frame 2 with identical snapshot MUST re-upload persistent buffers instead of dropping data.
    ctx.BeginFrame(2u, 2u);
    const auto f2Res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(f2Res))
        << std::get<aurora::FrameError>(f2Res).message;
    EXPECT_EQ(ctx.framePersistentCreates, 0u);
    EXPECT_GE(ctx.framePersistentCopies, frame1Copies);
    EXPECT_GT(ctx.framePersistentCopies, 0u);

    // Commit Frame 2.
    feature.OnFrameCommitted(2u);
    ctx.NotifyFrameCommitted();

    // Frame 3 with identical snapshot MUST import steady-state buffers with zero redundant copies.
    ctx.BeginFrame(3u, 3u);
    const auto f3Res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(f3Res))
        << std::get<aurora::FrameError>(f3Res).message;
    EXPECT_EQ(ctx.framePersistentCreates, 0u);
    EXPECT_EQ(ctx.framePersistentCopies, 0u);
    EXPECT_GT(ctx.framePersistentImports, 0u);
}

TEST(DecoupleWaterContributorBlindTest, CustomMeshInSnapshotUploadsWithoutSideChannelAndOnRetiredResets)
{
    ScopedSlangCompiler slangGuard;
    NativeFileSystem    bundle{FilePath(WATER_TEST_BUNDLE)};
    auto                loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature      feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    WaterStagedBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx.AsPrepareContext())));

    WaterRenderFrame frame;
    frame.drawCount                  = 1u;
    frame.compositeShading.debugView = WaterDebugView::WATER_DEPTH;
    frame.draws[0].bodyType          = WaterBodyType::RIVER;
    frame.draws[0].geometry.type     = WaterGeometryType::CUSTOM_MESH;
    frame.draws[0].customMeshAsset   = Uuid::Create();
    frame.draws[0].geometry.customMeshAsset = frame.draws[0].customMeshAsset;
    Transform trs;
    trs.translation             = {2.f, 1.f, -3.f};
    frame.draws[0].modelMatrix  = trs.ToMatrix();

    const auto                            customPatch = MakeCustomTrianglePatch();
    std::array<WaterEncodedDrawExtras, 1> extras      = {{
        {std::numeric_limits<uint32_t>::max(), customPatch, UINT64_C(0x9876543210)},
    }};
    const auto encoded = EncodeWaterFrame(frame, aurora::ViewportId{0u, 1u}, extras);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    const auto stage = MakeStageContext(ctx.view);

    // Frame 1: custom mesh uploaded directly from immutable snapshot (no RegisterCustomMesh).
    ctx.BeginFrame(1u, 1u);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    EXPECT_GT(ctx.framePersistentCreates, 0u);
    EXPECT_GT(ctx.framePersistentCopies, 0u);
    // Non-ocean frame skips FFT compute passes.
    EXPECT_TRUE(ctx.computePasses.empty());

    // Discard -> Frame 2 re-uploads.
    feature.OnFrameDiscarded(1u);
    ctx.NotifyFrameDiscarded();
    ctx.BeginFrame(2u, 2u);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    EXPECT_GT(ctx.framePersistentCopies, 0u);

    // Commit -> Frame 3 steady state has zero copies.
    feature.OnFrameCommitted(2u);
    ctx.NotifyFrameCommitted();
    ctx.BeginFrame(3u, 3u);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    EXPECT_EQ(ctx.framePersistentCopies, 0u);
    EXPECT_GT(ctx.framePersistentImports, 0u);

    // OnRetired clears GPU caches; re-preparing rebuilds fresh persistent buffers cleanly.
    feature.OnRetired();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx.AsPrepareContext())));
    ctx.BeginFrame(4u, 4u);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    EXPECT_GT(ctx.framePersistentCreates, 0u);
    EXPECT_GT(ctx.framePersistentCopies, 0u);
}
