//
// Created on 2026/12/22.
//

#include <water/render/WaterRenderFeature.h>

#include <array>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstddef>
#include <core/file/FileSystem.h>
#include <core/math/MathUtil.h>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <water/WaterSnapshot.h>
#include <water/body/OceanAnomaly.h>
#include <water/body/OceanWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>

using namespace sky;
using namespace sky::water;

namespace {
    struct AnomalyFakeBuffer {
        aurora::Buffer::Descriptor desc;
        bool                       initialized = false;
    };

    struct ForeignAnomalyWaterSnapshot final
        : aurora::SceneExtensionSnapshot<ForeignAnomalyWaterSnapshot, aurora::MakeSceneExtensionTypeId("test.water.ForeignAnomalySnapshot")> {
        uint32_t dummy = 1u;
    };

    class AnomalyBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(AnomalyBuildContext &o) : owner(o) {}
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
            AnomalyBuildContext &owner;
        };

    public:
        AnomalyBuildContext()
        {
            prepared            = std::make_shared<aurora::PreparedFrame>();
            inputs.prepared     = prepared;
            target.output       = {{0, 1}, 1, {128, 128}, aurora::PixelFormat::RGBA16_SFLOAT};
            target.color        = {1, 0};
            view.view.output    = {0, 1};
            view.view.depthMode = aurora::RenderDepthMode::REVERSE;
            view.view.view      = aurora::RenderIdentityMatrix();
            view.view.projection = aurora::RenderIdentityMatrix();
        }

        operator aurora::FrameFeaturePrepareContext &() noexcept { return prepareAdapter; }
        aurora::BackendCapabilities GetBackendCapabilities() const noexcept override { return caps; }
        std::optional<aurora::Image::Descriptor> GetImageDescriptor(aurora::GraphImageHandle image) const noexcept override
        {
            if (const auto it = imageDescs.find(image.index); it != imageDescs.end())
                return it->second;
            return {};
        }
        bool IsTransientImage(aurora::GraphImageHandle image) const noexcept override { return transientImages.contains(image.index); }
        const aurora::FrameBuildInputs &GetInputs() const override { return inputs; }
        std::optional<aurora::FrameRenderTarget> GetOutput(aurora::ViewportId id) const override
        {
            return id == target.output.viewport ? std::optional{target} : std::nullopt;
        }
        std::optional<aurora::GraphImageHandle> ResolveViewOutput(aurora::ViewOutputRef) const override { return {}; }
        std::optional<aurora::GraphImageHandle> ResolveImage(const aurora::RenderResourceKey &) const override { return {}; }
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
            return aurora::SamplerHandle{nextHandle++, 1u};
        }
        std::variant<aurora::FrameError, aurora::RasterBufferRange>
        Upload(std::span<const std::byte> bytes, aurora::BufferUsageFlags usage, uint64_t = 0) override
        {
            const uint32_t handleIndex = nextHandle++;
            uploads.push_back({usage, bytes.size()});
            uploadPayloads[handleIndex] = {usage, std::vector<std::byte>(bytes.begin(), bytes.end())};
            return aurora::RasterBufferRange{{1, handleIndex}, 0, bytes.size()};
        }
        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, aurora::ShaderResourceType) override
        {
            const uint32_t handleIndex = nextHandle++;
            uniformUploads[handleIndex].assign(bytes.begin(), bytes.end());
            return aurora::RasterUniformBinding{set, binding, {{1, handleIndex}, 0, bytes.size()}, 0};
        }
        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            if (!supportComputeMeshlets)
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
            return aurora::GraphBufferHandle{1, nextHandle++};
        }
        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &desc) override
        {
            const aurora::GraphImageHandle handle{1, nextHandle++};
            imageDescs[handle.index] = desc;
            transientImages.insert(handle.index);
            return handle;
        }
        std::variant<aurora::FrameError, aurora::FramePersistentBuffer>
        CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
        {
            if (!supportPersistentBuffers)
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
            const aurora::BufferHandle handle{nextHandle++, 1u};
            persistentBuffers[handle.index] = AnomalyFakeBuffer{desc, false};
            return MakePersistentBuffer(handle, desc);
        }
        std::variant<aurora::FrameError, aurora::FrameImportedBuffer>
        ImportPersistentBuffer(const aurora::FramePersistentBuffer &buf, aurora::CopyBufferState) override
        {
            if (!supportPersistentBuffers)
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
            const auto     bit         = persistentBuffers.find(buf.GetHandle().index);
            const bool     initialized = (bit != persistentBuffers.end()) && bit->second.initialized;
            const uint32_t handleIndex = nextHandle++;
            importedBuffers[handleIndex] = buf.GetHandle();
            return aurora::FrameImportedBuffer{aurora::GraphBufferHandle{1, handleIndex}, initialized};
        }
        aurora::FrameOperationResult Copy(aurora::BufferCopyPass pass) override
        {
            ++bufferCopies;
            aurora::BufferUsageFlags dstUsage;
            if (const auto dit = importedBuffers.find(pass.destination.index); dit != importedBuffers.end()) {
                if (const auto dstBufIt = persistentBuffers.find(dit->second.index); dstBufIt != persistentBuffers.end()) {
                    dstBufIt->second.initialized = true;
                    dstUsage                     = dstBufIt->second.desc.usage;
                }
            }
            if (const auto srcIt = uploadPayloads.find(pass.source.index); srcIt != uploadPayloads.end()) {
                const size_t avail = srcIt->second.second.size();
                const size_t off   = static_cast<size_t>(pass.sourceOffset);
                const size_t len   = static_cast<size_t>(pass.size);
                if (off + len <= avail) {
                    std::vector<std::byte> bytes(len);
                    std::memcpy(bytes.data(), srcIt->second.second.data() + off, len);
                    copiedPayloads.emplace_back(dstUsage, std::move(bytes));
                }
            }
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
        aurora::FrameOperationResult ClearImage(aurora::ClearImagePass) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Export(aurora::GraphBufferExport) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Export(aurora::GraphImageHandle) override { return aurora::FrameOperationComplete{}; }

        void SetCamera(const Vector3 &eye, const Vector3 &lookTarget, const Vector3 &upHint, float fovY, float nearZ, float farZ)
        {
            // Right-handed LookAt matching MakePerspectiveReverseZFinite (ret[2][3] == -1).
            Vector3 f = lookTarget - eye;
            f.Normalize();
            Vector3 r = f.Cross(upHint);
            r.Normalize();
            const Vector3 u = r.Cross(f);
            Matrix4       v = aurora::RenderIdentityMatrix();
            v.v[0] = r.x; v.v[1] = u.x; v.v[2]  = -f.x;
            v.v[4] = r.y; v.v[5] = u.y; v.v[6]  = -f.y;
            v.v[8] = r.z; v.v[9] = u.z; v.v[10] = -f.z;
            v.v[12] = -r.Dot(eye); v.v[13] = -u.Dot(eye); v.v[14] = f.Dot(eye);
            view.view.cameraPosition = eye;
            view.view.view           = v;
            view.view.projection     = MakePerspectiveReverseZFinite(fovY, 1.f, nearZ, farZ);
        }

        PrepareAdapter                                                              prepareAdapter{*this};
        aurora::RendererInfo                                                        info{aurora::API::VULKAN, 2, 1, 1};
        aurora::BackendCapabilities                                                 caps;
        std::shared_ptr<aurora::PreparedFrame>                                      prepared;
        aurora::FrameBuildInputs                                                    inputs;
        aurora::FrameRenderTarget                                                   target;
        aurora::PreparedViewData                                                    view;
        uint32_t                                                                    nextHandle = 10;
        uint32_t                                                                    bufferCopies             = 0;
        bool                                                                        supportPersistentBuffers = false;
        bool                                                                        supportComputeMeshlets   = false;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>     shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>> shaderTables;
        std::unordered_map<uint32_t, AnomalyFakeBuffer>                             persistentBuffers;
        std::unordered_map<uint32_t, aurora::Image::Descriptor>                     imageDescs;
        std::unordered_set<uint32_t>                                                transientImages;
        std::vector<std::pair<aurora::BufferUsageFlags, size_t>>                    uploads;
        std::unordered_map<uint32_t, aurora::BufferHandle>                          importedBuffers;
        std::vector<std::pair<aurora::BufferUsageFlags, std::vector<std::byte>>>      copiedPayloads;
        std::unordered_map<uint32_t, std::pair<aurora::BufferUsageFlags, std::vector<std::byte>>> uploadPayloads;
        std::unordered_map<uint32_t, std::vector<std::byte>>     uniformUploads;
        std::vector<aurora::FrameRasterPass>                     rasterPasses;
        std::vector<aurora::FrameComputePass>                    computePasses;
    };

    OceanWhirlpoolFeature MakeRenderWhirlpool(const Vector2 &center, WhirlpoolMode mode, float outerRadius = 32.f)
    {
        OceanWhirlpoolFeature w;
        w.enabled         = true;
        w.mode            = mode;
        w.centerXZ        = center;
        w.outerRadius     = outerRadius;
        w.coreRadius      = 3.5f;
        w.seamRadiusRatio = 0.78f;
        w.tangentialSpeed = 8.f;
        w.inflowSpeed     = 2.f;
        w.drawdownDepth   = 6.f;
        w.seed            = 7u;
        return w;
    }

    OceanBreakingWaveFeature MakeRenderBreakingWave(const Vector2 &center)
    {
        OceanBreakingWaveFeature b;
        b.enabled          = true;
        b.mode             = BreakingWaveMode::PLUNGING_RIBBON;
        b.centerXZ         = center;
        b.directionXZ      = {1.f, 0.f};
        b.crestLength      = 36.f;
        b.wavelength       = 18.f;
        b.waveHeight       = 4.5f;
        b.curlStrength     = 0.85f;
        b.barrelThickness  = 0.65f;
        b.phase            = 0.5f;
        b.cycleDuration    = 8.f;
        b.autoLoop         = true;
        b.trailLength      = 14.f;
        b.emitImpactRipple = false;
        return b;
    }

    aurora::SceneStageViewContext MakeAnomalyStageContext(const aurora::PreparedViewData &view, aurora::Extent2D extent = {128, 128})
    {
        aurora::SceneStageViewContext stage{view};
        stage.color            = {1, 0};
        stage.depth            = {1, 1};
        stage.extent           = extent;
        stage.temporalResponse = {1, 2};
        return stage;
    }

    WaterRenderFrame MakeAnomalyOceanFrame(const std::vector<OceanWhirlpoolFeature>    &wps,
                                           const std::vector<OceanBreakingWaveFeature> &bws,
                                           WaterDebugView                               debugView = WaterDebugView::NONE)
    {
        OceanBodyParams params;
        params.seaLevel      = 0.f;
        params.whirlpools    = wps;
        params.breakingWaves = bws;
        WaterShadingSettings shading;
        shading.debugView = debugView;
        OceanWaterBody ocean(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 4u, 16u, 2.0f, false}), shading);

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 2.0;
        snapshot.bodies           = {ocean.CaptureSurface()};

        WaterRenderFrame frame;
        EXPECT_FALSE(snapshot.BuildRenderFrame(nullptr, frame).has_value());
        frame.compositeShading.debugView = debugView;
        for (uint32_t i = 0; i < frame.drawCount; ++i)
            frame.draws[i].shading.debugView = debugView;
        return frame;
    }

    const aurora::FrameRasterPass *FindRasterPass(const AnomalyBuildContext &ctx, const char *label)
    {
        for (const auto &pass : ctx.rasterPasses) {
            if (pass.profileLabel == label)
                return &pass;
        }
        return nullptr;
    }
} // namespace

TEST(WaterAnomalyRender, PayloadV6RoundTripsAnomaliesAndRejectsCorruption)
{
    const auto frame = MakeAnomalyOceanFrame(
        {MakeRenderWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f),
         MakeRenderWhirlpool({80.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f),
         MakeRenderWhirlpool({10.f, 10.f}, WhirlpoolMode::HEIGHTFIELD, 20.f)},
        {MakeRenderBreakingWave({-25.f, 15.f}), MakeRenderBreakingWave({40.f, -35.f})},
        WaterDebugView::ANOMALY_PATCHES);

    const auto encoded = EncodeWaterFrame(frame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);
    EXPECT_TRUE(payload.bytes.empty());

    WaterRenderFeature feature;
    EXPECT_FALSE(feature.Validate(payload).has_value());

    const auto *snap = aurora::CastExtensionSnapshot<WaterFrameSnapshot>(payload.snapshot);
    ASSERT_NE(snap, nullptr);
    const auto decoded = DecodeWaterRenderFrame(payload);
    ASSERT_TRUE(std::holds_alternative<WaterRenderFrame>(decoded));
    const auto &out = std::get<WaterRenderFrame>(decoded);
    ASSERT_EQ(out.drawCount, 1u);
    EXPECT_EQ(out.draws[0].shading.debugView, WaterDebugView::ANOMALY_PATCHES);
    ASSERT_EQ(out.draws[0].whirlpoolCount, 3u);
    EXPECT_EQ(out.draws[0].whirlpools[0].mode, WhirlpoolMode::POLAR_FUNNEL);
    EXPECT_FLOAT_EQ(out.draws[0].whirlpools[1].centerXZ.x, 80.f);
    EXPECT_EQ(out.draws[0].whirlpools[2].mode, WhirlpoolMode::HEIGHTFIELD);
    ASSERT_EQ(out.draws[0].breakingWaveCount, 2u);
    EXPECT_FLOAT_EQ(out.draws[0].breakingWaves[0].centerXZ.x, -25.f);
    EXPECT_FLOAT_EQ(out.draws[0].breakingWaves[1].centerXZ.y, -35.f);

    // Corruption cases must fail validation and decoding.
    auto expectRejected = [&](const aurora::FrameExtensionPayload &bad, const char *label) {
        EXPECT_TRUE(feature.Validate(bad).has_value()) << label;
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(bad))) << label;
    };
    auto cloneMutated = [&](auto &&mutator) {
        auto copy = payload;
        auto s    = std::make_shared<WaterFrameSnapshot>(*snap);
        mutator(*s);
        copy.snapshot = std::move(s);
        return copy;
    };

    // Non-empty wire bytes rejected.
    {
        auto withBytes = payload;
        withBytes.bytes.push_back(1u);
        expectRejected(withBytes, "trailing wire bytes");
    }

    // Null or foreign snapshot type rejected.
    {
        auto missing = payload;
        missing.snapshot.reset();
        expectRejected(missing, "null snapshot");

        auto foreign     = payload;
        foreign.snapshot = std::make_shared<ForeignAnomalyWaterSnapshot>();
        expectRejected(foreign, "foreign snapshot");
    }

    // Enum == END in whirlpools[0].mode.
    {
        expectRejected(cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].whirlpools[0].mode = WhirlpoolMode::END; }), "enum END");
    }

    // Count > MAX_OCEAN_WHIRLPOOLS.
    {
        expectRejected(
            cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].whirlpoolCount = WaterStateLimits::MAX_OCEAN_WHIRLPOOLS + 1u; }),
            "whirlpoolCount > MAX");
    }

    // Invalid radii (coreRadius >= seamRadius).
    {
        expectRejected(cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].whirlpools[0].coreRadius = 30.f; }), "invalid radii");
    }

    // Overlapping POLAR_FUNNEL seamRadius circles.
    {
        expectRejected(cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].whirlpools[1].centerXZ.x = 10.f; }),
                       "overlapping POLAR_FUNNEL");
    }
}

TEST(WaterAnomalyRender, PassReflectionsUseFixedUboArraysWithNoNewStorageBuffers)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &resources = std::get<aurora::ShaderResources>(loaded);

    // WaterDepthPass: fixed UBO anomaly arrays present, zero STORAGE_BUFFER bindings.
    {
        aurora::ShaderTechnique tech;
        tech.vertex   = {.relativePath = "water/WaterDepth.slang", .entry = "VSMain"};
        tech.fragment = {.relativePath = "water/WaterDepth.slang", .entry = "FSMain"};
        const auto compiled = aurora::CompileShaderTechnique(resources, aurora::API::VULKAN, tech);
        ASSERT_TRUE(std::holds_alternative<aurora::RenderTechniqueData>(compiled)) << std::get<aurora::RendererError>(compiled).message;
        const auto &refl = std::get<aurora::RenderTechniqueData>(compiled).reflection;

        uint32_t storageCount = 0;
        for (const auto &res : refl.resources) {
            if (res.type == aurora::ShaderResourceType::STORAGE_BUFFER ||
                res.type == aurora::ShaderResourceType::STORAGE_BUFFER_DYNAMIC) {
                ++storageCount;
            }
        }
        EXPECT_EQ(storageCount, 0u);

        bool hasWpArray = false;
        bool hasBwArray = false;
        for (const auto &block : refl.blocks) {
            for (const auto &m : block.members) {
                if (m.name.find("whirlpool") != std::string::npos && m.arrayCount >= WaterStateLimits::MAX_OCEAN_WHIRLPOOLS)
                    hasWpArray = true;
                if (m.name.find("breaking") != std::string::npos && m.arrayCount >= WaterStateLimits::MAX_OCEAN_BREAKING_WAVES)
                    hasBwArray = true;
            }
        }
        EXPECT_TRUE(hasWpArray);
        EXPECT_TRUE(hasBwArray);
    }

    // WaterMeshletCullPass: exact fixed UBO hole-punch fields present, no new storage buffers beyond existing 3 (seeds, out, indirect).
    {
        aurora::ShaderTechnique tech;
        tech.compute = {.relativePath = "water/WaterMeshletCull.slang", .entry = "CSMain"};
        const auto compiled = aurora::CompileShaderTechnique(resources, aurora::API::VULKAN, tech);
        ASSERT_TRUE(std::holds_alternative<aurora::RenderTechniqueData>(compiled)) << std::get<aurora::RendererError>(compiled).message;
        const auto &refl = std::get<aurora::RenderTechniqueData>(compiled).reflection;

        uint32_t storageCount = 0;
        for (const auto &res : refl.resources) {
            if (res.type == aurora::ShaderResourceType::STORAGE_BUFFER ||
                res.type == aurora::ShaderResourceType::STORAGE_BUFFER_DYNAMIC) {
                ++storageCount;
            }
        }
        EXPECT_LE(storageCount, 3u);

        bool hasWpHoles        = false;
        bool hasBwPosDir       = false;
        bool hasBwExtents      = false;
        bool hasAnomalyCounts  = false;
        for (const auto &block : refl.blocks) {
            for (const auto &m : block.members) {
                if (m.name == "whirlpoolHoles" && m.arrayCount == WaterStateLimits::MAX_OCEAN_WHIRLPOOLS)
                    hasWpHoles = true;
                else if (m.name == "breakingHolesPosDir" && m.arrayCount == WaterStateLimits::MAX_OCEAN_BREAKING_WAVES)
                    hasBwPosDir = true;
                else if (m.name == "breakingHolesExtents" && m.arrayCount == WaterStateLimits::MAX_OCEAN_BREAKING_WAVES)
                    hasBwExtents = true;
                else if (m.name == "anomalyHoleCounts" && m.size == 16u)
                    hasAnomalyCounts = true;
            }
        }
        EXPECT_TRUE(hasWpHoles);
        EXPECT_TRUE(hasBwPosDir);
        EXPECT_TRUE(hasBwExtents);
        EXPECT_TRUE(hasAnomalyCounts);
    }

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterAnomalyRender, DebugViewBuildsOffscreenAnomalyCulledAndCpuSoftMeshletHolePunched)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    AnomalyBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    const auto stage = MakeAnomalyStageContext(ctx.view, {128, 128});

    auto buildFrame = [&](const WaterRenderFrame &frame) {
        ctx.rasterPasses.clear();
        ctx.computePasses.clear();
        ctx.uploads.clear();
        const auto enc = EncodeWaterFrame(frame, {0, 1});
        EXPECT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(enc));
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc));
        EXPECT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res));
    };

    // Camera looking forward toward +Z; baseline ocean without anomalies.
    ctx.SetCamera({0.f, 20.f, -40.f}, {0.f, 0.f, 40.f}, {0.f, 1.f, 0.f}, 0.9f, 0.2f, 1000.f);
    buildFrame(MakeAnomalyOceanFrame({}, {}, WaterDebugView::ANOMALY_PATCHES));
    const auto *baseDepth = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(baseDepth, nullptr);
    const size_t baseDrawCount = baseDepth->draws.size();

    // Offscreen POLAR_FUNNEL far behind camera MUST be frustum-culled on CPU.
    buildFrame(MakeAnomalyOceanFrame({MakeRenderWhirlpool({0.f, -600.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f)}, {},
                                     WaterDebugView::ANOMALY_PATCHES));
    const auto *offscreenDepth = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(offscreenDepth, nullptr);
    EXPECT_EQ(offscreenDepth->draws.size(), baseDrawCount);

    // Visible POLAR_FUNNEL right in front of camera MUST emit an additional polar funnel draw.
    buildFrame(MakeAnomalyOceanFrame({MakeRenderWhirlpool({0.f, 40.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f)}, {},
                                     WaterDebugView::ANOMALY_PATCHES));
    const auto *visibleDepth = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(visibleDepth, nullptr);
    EXPECT_GT(visibleDepth->draws.size(), baseDrawCount);

    // CPU soft-meshlet hole-punch: looking straight down at a large POLAR_FUNNEL culls inner base ocean meshlets.
    ctx.SetCamera({0.f, 60.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, 1.0f, 0.2f, 500.f);
    buildFrame(MakeAnomalyOceanFrame({}, {}, WaterDebugView::NONE));
    const auto *noHolePass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(noHolePass, nullptr);
    ASSERT_FALSE(noHolePass->draws.empty());
    ASSERT_TRUE(noHolePass->draws[0].indexed.has_value());
    const uint32_t baseInstances = noHolePass->draws[0].indexed->command.instanceCount;

    auto bigFunnel            = MakeRenderWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 180.f);
    bigFunnel.seamRadiusRatio = 0.85f;
    buildFrame(MakeAnomalyOceanFrame({bigFunnel}, {}, WaterDebugView::NONE));
    const auto *holePass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(holePass, nullptr);
    ASSERT_FALSE(holePass->draws.empty());
    ASSERT_TRUE(holePass->draws[0].indexed.has_value());
    const uint32_t punchedInstances = holePass->draws[0].indexed->command.instanceCount;
    EXPECT_LT(punchedInstances, baseInstances);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterAnomalyRender, PlungingRibbonObbHolePunchAndDyingRibbonGuard)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &resources = std::get<aurora::ShaderResources>(loaded);

    // Reflect breakingTiming offset inside WaterDepthPass UBO to inspect holeActive bit 4u directly.
    aurora::ShaderTechnique depthTech;
    depthTech.vertex   = {.relativePath = "water/WaterDepth.slang", .entry = "VSMain"};
    depthTech.fragment = {.relativePath = "water/WaterDepth.slang", .entry = "FSMain"};
    const auto depthCompiled = aurora::CompileShaderTechnique(resources, aurora::API::VULKAN, depthTech);
    ASSERT_TRUE(std::holds_alternative<aurora::RenderTechniqueData>(depthCompiled)) << std::get<aurora::RendererError>(depthCompiled).message;
    const auto &depthRefl = std::get<aurora::RenderTechniqueData>(depthCompiled).reflection;

    bool     foundTiming    = false;
    uint32_t timingSet      = 0u;
    uint32_t timingBinding  = 0u;
    uint32_t timingOffset   = 0u;
    uint32_t timingStride   = 16u;
    for (const auto &block : depthRefl.blocks) {
        for (const auto &m : block.members) {
            if (m.name == "breakingTiming" && m.arrayCount == WaterStateLimits::MAX_OCEAN_BREAKING_WAVES) {
                foundTiming   = true;
                timingSet     = block.set;
                timingBinding = block.binding;
                timingOffset  = m.offset;
                timingStride  = m.arrayStride > 0u ? m.arrayStride : 16u;
            }
        }
    }
    EXPECT_TRUE(foundTiming);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    AnomalyBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    const auto stage = MakeAnomalyStageContext(ctx.view, {128, 128});

    auto buildFrame = [&](const WaterRenderFrame &frame) {
        ctx.rasterPasses.clear();
        ctx.computePasses.clear();
        ctx.uploads.clear();
        ctx.uniformUploads.clear();
        const auto enc = EncodeWaterFrame(frame, {0, 1});
        ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(enc));
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc));
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res));
    };

    auto readHoleActiveBit = [&](const aurora::FrameRasterPass &pass, uint32_t drawIndex, uint32_t bwIndex) -> bool {
        if (!foundTiming || drawIndex >= pass.draws.size())
            return false;
        const auto &draw = pass.draws[drawIndex];
        if (timingSet >= draw.groups.size() || !draw.groups[timingSet].group)
            return false;
        for (const auto &b : draw.groups[timingSet].group->GetData().buffers) {
            if (b.binding != timingBinding)
                continue;
            const auto it = ctx.uniformUploads.find(b.range.buffer.index);
            if (it == ctx.uniformUploads.end())
                continue;
            const size_t off = static_cast<size_t>(b.range.offset) + static_cast<size_t>(timingOffset) +
                               static_cast<size_t>(bwIndex) * timingStride + 3u * sizeof(float);
            if (off + sizeof(float) > it->second.size())
                continue;
            float w = 0.f;
            std::memcpy(&w, it->second.data() + off, sizeof(float));
            uint32_t bits = 0u;
            if (std::isfinite(w) && w >= 1.f && std::floor(w) == w) {
                bits = static_cast<uint32_t>(w);
            } else {
                std::memcpy(&bits, &w, sizeof(uint32_t));
            }
            return (bits & 4u) != 0u;
        }
        return false;
    };

    // Straight-down camera covering the inner 4x4 ocean meshlets around origin.
    ctx.SetCamera({0.f, 80.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, 1.2f, 0.2f, 600.f);
    buildFrame(MakeAnomalyOceanFrame({}, {}, WaterDebugView::NONE));
    const auto *baselinePass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(baselinePass, nullptr);
    ASSERT_FALSE(baselinePass->draws.empty());
    ASSERT_TRUE(baselinePass->draws[0].indexed.has_value());
    const size_t   baseDrawCount = baselinePass->draws.size();
    const uint32_t baseInstances = baselinePass->draws[0].indexed->command.instanceCount;
    ASSERT_GT(baseInstances, 0u);

    // Active drawn PLUNGING_RIBBON punches an OBB hole (culling strictly interior meshlets while keeping perimeter meshlets) and sets holeActive bit 4u.
    auto activeRibbon            = MakeRenderBreakingWave({0.f, 0.f});
    activeRibbon.crestLength     = 110.f;
    activeRibbon.wavelength      = 110.f;
    activeRibbon.waveHeight      = 6.f;
    activeRibbon.autoLoop        = false;
    activeRibbon.phase           = 0.55f;
    buildFrame(MakeAnomalyOceanFrame({}, {activeRibbon}, WaterDebugView::NONE));
    const auto *activePass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(activePass, nullptr);
    EXPECT_GT(activePass->draws.size(), baseDrawCount);
    ASSERT_TRUE(activePass->draws[0].indexed.has_value());
    EXPECT_GT(activePass->draws[0].indexed->command.instanceCount, 0u);
    EXPECT_LT(activePass->draws[0].indexed->command.instanceCount, baseInstances);
    EXPECT_TRUE(readHoleActiveBit(*activePass, 0u, 0u));

    // Dying/low-amplitude PLUNGING_RIBBON (peakAmp < 0.03f) MUST NOT set holeActive bit 4u or punch an OBB hole.
    auto dyingRibbon        = activeRibbon;
    dyingRibbon.waveHeight  = 0.02f;
    buildFrame(MakeAnomalyOceanFrame({}, {dyingRibbon}, WaterDebugView::NONE));
    const auto *dyingPass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(dyingPass, nullptr);
    ASSERT_TRUE(dyingPass->draws[0].indexed.has_value());
    EXPECT_EQ(dyingPass->draws[0].indexed->command.instanceCount, baseInstances);
    EXPECT_FALSE(readHoleActiveBit(*dyingPass, 0u, 0u));

    // Frustum-culled offscreen PLUNGING_RIBBON MUST NOT set holeActive bit 4u or punch a hole.
    auto offscreenRibbon        = activeRibbon;
    offscreenRibbon.centerXZ    = {0.f, 1200.f};
    offscreenRibbon.crestLength = 36.f;
    offscreenRibbon.wavelength  = 18.f;
    buildFrame(MakeAnomalyOceanFrame({}, {offscreenRibbon}, WaterDebugView::NONE));
    const auto *offPass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(offPass, nullptr);
    EXPECT_EQ(offPass->draws.size(), baseDrawCount);
    ASSERT_TRUE(offPass->draws[0].indexed.has_value());
    EXPECT_EQ(offPass->draws[0].indexed->command.instanceCount, baseInstances);
    EXPECT_FALSE(readHoleActiveBit(*offPass, 0u, 0u));

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterAnomalyRender, TemplateMeshesSelectAllFourUint16SafeLodTiers)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    AnomalyBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    const auto stage = MakeAnomalyStageContext(ctx.view, {128, 128});

    auto captureAnomalyDraw = [&](const std::vector<OceanWhirlpoolFeature>    &wps,
                                  const std::vector<OceanBreakingWaveFeature> &bws,
                                  float                                        camDist,
                                  aurora::RasterDraw                          &outDraw,
                                  std::vector<std::pair<aurora::BufferUsageFlags, size_t>> &outUploads) -> bool {
        ctx.SetCamera({0.f, camDist * 0.5f, -camDist * 0.8660254f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, 1.0f, 0.2f, 2000.f);
        ctx.rasterPasses.clear();
        ctx.computePasses.clear();
        ctx.uploads.clear();
        const auto enc = EncodeWaterFrame(MakeAnomalyOceanFrame(wps, bws, WaterDebugView::NONE), {0, 1});
        if (!std::holds_alternative<aurora::FrameExtensionPayload>(enc))
            return false;
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc));
        if (!std::holds_alternative<aurora::FrameOperationComplete>(res))
            return false;
        const auto *depthPass = FindRasterPass(ctx, "water.depth");
        if (!depthPass || depthPass->draws.size() < 2u)
            return false;
        outDraw    = depthPass->draws.back();
        outUploads = ctx.uploads;
        return outDraw.indexed.has_value();
    };

    // POLAR_FUNNEL 4 tiers: 64x128 (<2.2), 40x80 (<5.0), 24x48 (<10.0), 12x24 (>=10.0).
    constexpr std::array<uint32_t, 4> kFunnelExpectedIndices = {
        64u * 128u * 6u,
        40u * 80u * 6u,
        24u * 48u * 6u,
        12u * 24u * 6u,
    };
    static_assert((64u + 1u) * (128u + 1u) <= 65535u);
    constexpr std::array<float, 4> kFunnelDistances = {30.f, 110.f, 200.f, 400.f};
    const auto funnel = MakeRenderWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f);
    for (size_t tier = 0; tier < 4u; ++tier) {
        aurora::RasterDraw                                       draw;
        std::vector<std::pair<aurora::BufferUsageFlags, size_t>> uploads;
        ASSERT_TRUE(captureAnomalyDraw({funnel}, {}, kFunnelDistances[tier], draw, uploads)) << "funnel tier " << tier;
        EXPECT_EQ(draw.indexed->type, aurora::IndexType::U16) << "funnel tier " << tier;
        EXPECT_EQ(draw.indexed->command.indexCount, kFunnelExpectedIndices[tier]) << "funnel tier " << tier;
        for (const auto &u : uploads) {
            if (u.first.TestBit(aurora::BufferUsageFlagBit::VERTEX))
                EXPECT_LE(u.second / sizeof(WaterMeshVertex), 65535u) << "funnel tier " << tier;
        }
    }

    // PLUNGING_RIBBON 4 tiers: 144x72 (<2.5), 96x48 (<5.5), 56x28 (<11.0), 28x16 (>=11.0).
    constexpr std::array<uint32_t, 4> kRibbonExpectedIndices = {
        144u * 72u * 6u,
        96u * 48u * 6u,
        56u * 28u * 6u,
        28u * 16u * 6u,
    };
    static_assert((144u + 1u) * (72u + 1u) <= 65535u);
    constexpr std::array<float, 4> kRibbonDistances = {28.f, 75.f, 160.f, 320.f};
    auto ribbon       = MakeRenderBreakingWave({0.f, 0.f});
    ribbon.autoLoop   = false;
    ribbon.phase      = 0.55f;
    ribbon.waveHeight = 4.5f;
    for (size_t tier = 0; tier < 4u; ++tier) {
        aurora::RasterDraw                                       draw;
        std::vector<std::pair<aurora::BufferUsageFlags, size_t>> uploads;
        ASSERT_TRUE(captureAnomalyDraw({}, {ribbon}, kRibbonDistances[tier], draw, uploads)) << "ribbon tier " << tier;
        EXPECT_EQ(draw.indexed->type, aurora::IndexType::U16) << "ribbon tier " << tier;
        EXPECT_EQ(draw.indexed->command.indexCount, kRibbonExpectedIndices[tier]) << "ribbon tier " << tier;
        for (const auto &u : uploads) {
            if (u.first.TestBit(aurora::BufferUsageFlagBit::VERTEX))
                EXPECT_LE(u.second / sizeof(WaterMeshVertex), 65535u) << "ribbon tier " << tier;
        }
    }

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterAnomalyRender, PayloadValidationRejectsInvalidBreakingWavesGeometryAndExtras)
{
    auto frame = MakeAnomalyOceanFrame(
        {MakeRenderWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f)},
        {MakeRenderBreakingWave({25.f, 0.f})},
        WaterDebugView::NONE);
    frame.source            = WaterStamp{Uuid::Create(), 1u, 2u, 3u, 4u};
    frame.synchronizedClock = true;

    const auto encoded = EncodeWaterFrame(frame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);
    ASSERT_TRUE(payload.bytes.empty());
    const auto *snap = aurora::CastExtensionSnapshot<WaterFrameSnapshot>(payload.snapshot);
    ASSERT_NE(snap, nullptr);

    WaterRenderFeature feature;

    auto expectFullRejected = [&](const aurora::FrameExtensionPayload &bad, const char *label) {
        EXPECT_TRUE(feature.Validate(bad).has_value()) << label;
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterRenderFrame(bad))) << label;
    };
    auto cloneMutated = [&](auto &&mutator) {
        auto copy = payload;
        auto s    = std::make_shared<WaterFrameSnapshot>(*snap);
        mutator(*s);
        copy.snapshot = std::move(s);
        return copy;
    };

    // Invalid geometry enum and non-finite geometry values rejected.
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].geometry.type = WaterGeometryType::END; }),
                       "geometry.type = END");
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) {
                           s.frame.draws[0].geometry.extentX = std::numeric_limits<float>::quiet_NaN();
                       }),
                       "geometry.extentX = NaN");
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) {
                           s.frame.draws[0].geometry.elevation = std::numeric_limits<float>::infinity();
                       }),
                       "geometry.elevation = Inf");

    // Invalid breaking wave mode, count, and waveHeight rejected.
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].breakingWaves[0].mode = BreakingWaveMode::END; }),
                       "breakingWaves[0].mode = END");
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) {
                           s.frame.draws[0].breakingWaveCount = WaterStateLimits::MAX_OCEAN_BREAKING_WAVES + 1u;
                       }),
                       "breakingWaveCount > MAX");
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) { s.frame.draws[0].breakingWaves[0].waveHeight = 0.f; }),
                       "breakingWaves[0].waveHeight = 0");

    // Out-of-range flowResourceIndex and drawExtras mismatch rejected.
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) { s.drawExtras[0].flowResourceIndex = 0u; }),
                       "out-of-range flowResourceIndex");
    expectFullRejected(cloneMutated([](WaterFrameSnapshot &s) { s.drawExtras.clear(); }), "drawExtras size mismatch");
}

TEST(WaterAnomalyRender, SimpleMeshOceanWithPolarFunnelMaintainsHoleAndDrawConsistency)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &resources = std::get<aurora::ShaderResources>(loaded);

    aurora::ShaderTechnique depthTech;
    depthTech.vertex   = {.relativePath = "water/WaterDepth.slang", .entry = "VSMain"};
    depthTech.fragment = {.relativePath = "water/WaterDepth.slang", .entry = "FSMain"};
    const auto depthCompiled = aurora::CompileShaderTechnique(resources, aurora::API::VULKAN, depthTech);
    ASSERT_TRUE(std::holds_alternative<aurora::RenderTechniqueData>(depthCompiled));
    const auto &depthRefl = std::get<aurora::RenderTechniqueData>(depthCompiled).reflection;

    struct MemberLoc {
        bool     found   = false;
        uint32_t set     = 0u;
        uint32_t binding = 0u;
        uint32_t offset  = 0u;
    };
    auto findMember = [&](const char *name) -> MemberLoc {
        MemberLoc loc;
        for (const auto &block : depthRefl.blocks) {
            for (const auto &m : block.members) {
                if (m.name == name) {
                    loc.found   = true;
                    loc.set     = block.set;
                    loc.binding = block.binding;
                    loc.offset  = m.offset;
                    return loc;
                }
            }
        }
        return loc;
    };
    const auto metaLoc  = findMember("anomalyMeta");
    const auto seamLoc  = findMember("whirlpoolSeamAndSpeed");
    const auto flagsLoc = findMember("whirlpoolFoamAndSeed");
    ASSERT_TRUE(metaLoc.found);
    ASSERT_TRUE(seamLoc.found);
    ASSERT_TRUE(flagsLoc.found);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    AnomalyBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));
    ctx.SetCamera({0.f, 60.f, -40.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, 1.0f, 0.2f, 600.f);

    const auto stage = MakeAnomalyStageContext(ctx.view, {128, 128});

    auto readVec4 = [&](const aurora::FrameRasterPass &pass, const MemberLoc &loc) -> std::array<float, 4> {
        std::array<float, 4> out{};
        if (pass.draws.empty() || loc.set >= pass.draws[0].groups.size() || !pass.draws[0].groups[loc.set].group)
            return out;
        for (const auto &b : pass.draws[0].groups[loc.set].group->GetData().buffers) {
            if (b.binding != loc.binding)
                continue;
            const auto it = ctx.uniformUploads.find(b.range.buffer.index);
            if (it == ctx.uniformUploads.end())
                continue;
            const size_t off = static_cast<size_t>(b.range.offset) + static_cast<size_t>(loc.offset);
            if (off + sizeof(out) <= it->second.size())
                std::memcpy(out.data(), it->second.data() + off, sizeof(out));
            break;
        }
        return out;
    };

    const auto wp = MakeRenderWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, 32.f);

    // Baseline INFINITE_OCEAN_MESH with active POLAR_FUNNEL emits funnel draw + active hole flags.
    {
        ctx.rasterPasses.clear();
        ctx.uniformUploads.clear();
        const auto enc = EncodeWaterFrame(MakeAnomalyOceanFrame({wp}, {}, WaterDebugView::NONE), {0, 1});
        ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(enc));
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
            feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc))));
    }
    const auto *infPass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(infPass, nullptr);
    ASSERT_EQ(infPass->draws.size(), 2u);
    const auto infMeta  = readVec4(*infPass, metaLoc);
    const auto infSeam  = readVec4(*infPass, seamLoc);
    const auto infFlags = readVec4(*infPass, flagsLoc);

    // OCEAN body using SIMPLE_MESH + active POLAR_FUNNEL must either emit funnel draw or disable base hole discard.
    OceanBodyParams simpleParams;
    simpleParams.seaLevel      = 0.f;
    simpleParams.boundsMin     = {-200.f, -20.f, -200.f};
    simpleParams.boundsMax     = {200.f, 20.f, 200.f};
    simpleParams.whirlpools    = {wp};
    OceanWaterBody simpleOcean(Uuid::Create(), simpleParams, std::make_unique<GerstnerWaveSimulator>(),
                               std::make_unique<SimpleMeshGeometry>(SimpleMeshSettings{16u, 16u, false}));
    WaterSnapshot snapshot;
    snapshot.wavePhaseSeconds = 2.0;
    snapshot.bodies           = {simpleOcean.CaptureSurface()};
    WaterRenderFrame simpleFrame;
    ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, simpleFrame).has_value());

    ctx.rasterPasses.clear();
    ctx.uniformUploads.clear();
    const auto simpleEnc = EncodeWaterFrame(simpleFrame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(simpleEnc));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(simpleEnc))));

    const auto *simplePass = FindRasterPass(ctx, "water.depth");
    ASSERT_NE(simplePass, nullptr);
    ASSERT_GE(simplePass->draws.size(), 1u);
    const auto simpleMeta  = readVec4(*simplePass, metaLoc);
    const auto simpleSeam  = readVec4(*simplePass, seamLoc);
    const auto simpleFlags = readVec4(*simplePass, flagsLoc);

    const bool hasFunnelDraw = simplePass->draws.size() > 1u;
    const bool holeDisabledInUbo =
        (simpleMeta != infMeta) || (simpleSeam != infSeam) || (simpleFlags != infFlags);
    EXPECT_TRUE(hasFunnelDraw || holeDisabledInUbo);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterAnomalyRender, OceanOctreeCacheKeyInvalidatesWhenNonFollowCameraCenterOffsetTranslates)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    AnomalyBuildContext ctx;
    ctx.supportPersistentBuffers = true;
    ctx.supportComputeMeshlets   = true;
    ctx.prepared->extensions.push_back(aurora::FrameExtensionPayload{.conservativeRasterVisibility = true});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));
    ctx.SetCamera({0.f, 80.f, -80.f}, {200.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, 1.2f, 0.2f, 2000.f);

    const auto stage = MakeAnomalyStageContext(ctx.view, {256, 256});

    auto makeNonFollowOceanFrame = [&](const Vector3 &bMin, const Vector3 &bMax) {
        OceanBodyParams params;
        params.seaLevel  = 0.f;
        params.boundsMin = bMin;
        params.boundsMax = bMax;
        OceanWaterBody ocean(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 4u, 16u, 2.0f, false}));
        WaterSnapshot snap;
        snap.wavePhaseSeconds = 1.0;
        snap.bodies           = {ocean.CaptureSurface()};
        WaterRenderFrame frame;
        EXPECT_FALSE(snap.BuildRenderFrame(nullptr, frame).has_value());
        return frame;
    };

    auto computeUploadedSeedMeanX = [&]() -> std::optional<double> {
        auto tryExtractMean = [](aurora::BufferUsageFlags usage, const std::vector<std::byte> &bytes) -> std::optional<double> {
            if (!usage.TestBit(aurora::BufferUsageFlagBit::STORAGE))
                return std::nullopt;
            if (bytes.size() % sizeof(WaterPatchInstance) != 0u || bytes.empty())
                return std::nullopt;
            const size_t count = bytes.size() / sizeof(WaterPatchInstance);
            std::vector<WaterPatchInstance> instances(count);
            std::memcpy(instances.data(), bytes.data(), bytes.size());
            double sumX = 0.0;
            for (const auto &inst : instances)
                sumX += static_cast<double>(inst.originAndScaleX.x);
            return sumX / static_cast<double>(count);
        };
        for (const auto &[usage, bytes] : ctx.copiedPayloads) {
            if (const auto mean = tryExtractMean(usage, bytes))
                return mean;
        }
        for (const auto &[handleIdx, entry] : ctx.uploadPayloads) {
            (void)handleIdx;
            if (const auto mean = tryExtractMean(entry.first, entry.second))
                return mean;
        }
        return std::nullopt;
    };

    // Frame 1: centerOffset = {0, 0, 0}.
    const auto enc1 = EncodeWaterFrame(makeNonFollowOceanFrame({-256.f, -50.f, -256.f}, {256.f, 50.f, 256.f}), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(enc1));
    ctx.prepared->packetSequence = 1u;
    ctx.prepared->extensions     = {aurora::FrameExtensionPayload{.conservativeRasterVisibility = true},
                                    std::get<aurora::FrameExtensionPayload>(enc1)};
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc1))));
    feature.OnFrameCommitted(1u);
    const auto meanX1 = computeUploadedSeedMeanX();
    ASSERT_TRUE(meanX1.has_value());

    // Frame 2: identical camera & viewProj, centerOffset translated by +500m in X.
    ctx.uploads.clear();
    ctx.uploadPayloads.clear();
    ctx.copiedPayloads.clear();
    ctx.bufferCopies = 0u;
    const auto enc2 = EncodeWaterFrame(makeNonFollowOceanFrame({244.f, -50.f, -256.f}, {756.f, 50.f, 256.f}), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(enc2));
    ctx.prepared->packetSequence = 2u;
    ctx.prepared->extensions     = {aurora::FrameExtensionPayload{.conservativeRasterVisibility = true},
                                    std::get<aurora::FrameExtensionPayload>(enc2)};
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc2))));
    feature.OnFrameCommitted(2u);
    EXPECT_GE(ctx.bufferCopies, 1u);
    const auto meanX2 = computeUploadedSeedMeanX();
    ASSERT_TRUE(meanX2.has_value());
    EXPECT_GT(*meanX2, *meanX1 + 150.0);

    // Frame 3: unchanged centerOffset reuses cache cleanly.
    ctx.uploads.clear();
    ctx.uploadPayloads.clear();
    ctx.copiedPayloads.clear();
    ctx.bufferCopies             = 0u;
    ctx.prepared->packetSequence = 3u;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(enc2))));
    feature.OnFrameCommitted(3u);
    EXPECT_EQ(ctx.bufferCopies, 0u);
    EXPECT_TRUE(ctx.uploads.empty());

    aurora::ShaderCompilerFactory::Get().Register(previous);
}
