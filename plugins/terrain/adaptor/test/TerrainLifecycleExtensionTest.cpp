#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Matrix4.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainRenderFeature.h>
#include <terrain/adaptor/TerrainRenderSource.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace sky::terrain::blind_test {
    namespace {

        constexpr float kPi = 3.14159265358979323846f;

        Matrix4 MakeForwardPerspectiveZeroToOne(float fovyRadians, float aspect, float nearZ, float farZ)
        {
            const float invHalfTan = std::cos(0.5f * fovyRadians) / std::sin(0.5f * fovyRadians);
            Matrix4     ret;
            ret[0][0] = invHalfTan / aspect;
            ret[1][1] = invHalfTan;
            ret[2][2] = -farZ / (farZ - nearZ);
            ret[2][3] = -1.f;
            ret[3][2] = -(farZ * nearZ) / (farZ - nearZ);
            return ret;
        }

        std::shared_ptr<aurora::ShaderFileSystem> MakeVirtualTerrainShaderFiles()
        {
            auto fs = std::make_shared<aurora::ShaderFileSystem>();
            fs->AddVirtualFile("terrain/TerrainClipmap.slang", "// mock terrain clipmap shader\n");
            fs->AddVirtualFile("terrain/TerrainClipmap.slang.json", R"({"entries":["VSMain","FSMain","FSDepth"],"variants":[]})");
            fs->AddVirtualFile("terrain/TerrainCull.slang", "// mock terrain cull shader\n");
            fs->AddVirtualFile("terrain/TerrainCull.slang.json", R"({"entries":["CSResetArgs","CSCullBlocks"],"variants":[]})");
            return fs;
        }

        class MockTerrainShaderCompiler final : public aurora::IShaderCompiler {
        public:
            aurora::ShaderProducerIdentity GetProducerIdentity() const override
            {
                return {"terrain-lifecycle-mock", "1", 1u, aurora::ShaderReflection::kProtocolVersion, 0u};
            }
            bool InspectVariants(const aurora::ShaderCompileDesc &, std::vector<aurora::ShaderVariantBinding> &, std::string &) override
            {
                return true;
            }
            bool Compile(const aurora::ShaderCompileDesc &desc, aurora::ShaderCompileResult &out) override
            {
                static constexpr std::array<uint8_t, 20> kMinimalSpirv = {
                    3u, 2u, 35u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
                out                         = {};
                out.identity                = {.sourcePath  = desc.sourcePath,
                                               .sourceEntry = desc.entry,
                                               .nativeEntry = desc.entry,
                                               .stage       = desc.stage,
                                               .sourceHash  = desc.sourceHash,
                                               .variantHash = desc.variantHash,
                                               .layoutFp    = desc.layoutFp,
                                               .schemaFp    = desc.schemaFp,
                                               .environment = desc.environment,
                                               .producer    = GetProducerIdentity()};
                out.reflection.kind         = aurora::ShaderReflectionKind::STAGE;
                out.reflection.complete     = true;
                out.reflection.stages       = aurora::ShaderStageFlags(desc.stage);
                out.reflection.bindingModel = aurora::ShaderBindingModel::VULKAN_DESCRIPTORS;
                out.data.assign(kMinimalSpirv.begin(), kMinimalSpirv.end());
                return aurora::SealShaderArtifact(out, out.errorInfo);
            }
        };

        struct ScopedTerrainCompiler final {
            MockTerrainShaderCompiler compiler;
            aurora::IShaderCompiler  *previous     = aurora::ShaderCompilerFactory::Get().GetCompiler();
            bool                      prevMemCache = aurora::ShaderCacheService::Get().IsMemoryOnlyCacheEnabled();

            ScopedTerrainCompiler()
            {
                aurora::ShaderCacheService::Get().ResetForTesting();
                aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
                aurora::ShaderCompilerFactory::Get().Register(&compiler);
            }
            ~ScopedTerrainCompiler()
            {
                aurora::ShaderCompilerFactory::Get().Register(previous);
                aurora::ShaderCacheService::Get().ResetForTesting();
                aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(prevMemCache);
            }
        };

        class MockTerrainPrepareContext final : public aurora::FrameFeaturePrepareContext {
        public:
            MockTerrainPrepareContext()
            {
                frame           = std::make_shared<aurora::PreparedFrame>();
                inputs.prepared = frame;
            }

            aurora::RendererInfo GetRendererInfo() const override
            {
                return aurora::RendererInfo{.backend = aurora::API::VULKAN};
            }
            const aurora::FrameBuildInputs &GetInputs() const override { return inputs; }

            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
            {
                const aurora::ShaderHandle handle{nextShaderId++, 1u};
                liveShaders[handle.index] = std::make_shared<aurora::ShaderReflection>(data.reflection);
                return handle;
            }
            aurora::FrameOperationResult DestroyShader(aurora::ShaderHandle handle) override
            {
                liveShaders.erase(handle.index);
                return aurora::FrameOperationComplete{};
            }
            std::shared_ptr<const aurora::ShaderReflection> GetShaderReflection(aurora::ShaderHandle handle) const noexcept override
            {
                const auto it = liveShaders.find(handle.index);
                return it == liveShaders.end() ? nullptr : it->second;
            }
            std::variant<aurora::FrameError, aurora::BufferHandle> CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
            {
                const aurora::BufferHandle handle{nextBufferId++, 1u};
                aurora::BackendBufferDesc  bd{};
                bd.size                   = desc.size;
                bd.usage                  = desc.usage;
                bd.memory                 = desc.memory;
                liveBuffers[handle.index] = {bd, std::vector<uint8_t>(static_cast<size_t>(desc.size), 0u)};
                return handle;
            }
            aurora::FrameOperationResult DestroyPersistentBuffer(aurora::BufferHandle handle) override
            {
                liveBuffers.erase(handle.index);
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult WritePersistentBuffer(aurora::BufferHandle handle, uint64_t offset, std::span<const std::byte> data) override
            {
                const auto it = liveBuffers.find(handle.index);
                if (it == liveBuffers.end() || offset + data.size() > it->second.second.size()) {
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Buffer write out of bounds"};
                }
                if (!data.empty()) {
                    std::memcpy(it->second.second.data() + offset, data.data(), data.size());
                }
                return aurora::FrameOperationComplete{};
            }
            std::optional<aurora::BackendBufferDesc> GetBufferDesc(aurora::BufferHandle handle) const noexcept override
            {
                const auto it = liveBuffers.find(handle.index);
                return it == liveBuffers.end() ? std::nullopt : std::optional<aurora::BackendBufferDesc>{it->second.first};
            }

            std::shared_ptr<aurora::PreparedFrame>                                         frame;
            aurora::FrameBuildInputs                                                       inputs;
            uint32_t                                                                       nextShaderId = 1u;
            uint32_t                                                                       nextBufferId = 1u;
            std::map<uint32_t, std::shared_ptr<const aurora::ShaderReflection>>            liveShaders;
            std::map<uint32_t, std::pair<aurora::BackendBufferDesc, std::vector<uint8_t>>> liveBuffers;
        };

        // Public-only FrameGraphBuildContext auditing that unbound worlds emit zero raster or compute passes.
        class AuditingBuildContext final : public aurora::FrameGraphBuildContext {
        public:
            explicit AuditingBuildContext(const aurora::FrameBuildInputs &inInputs) : inputs(inInputs) {}

            std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
            {
                return aurora::GraphBufferHandle{nextBuf++};
            }
            std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &) override
            {
                return aurora::GraphImageHandle{nextImg++};
            }
            aurora::FrameOperationResult Copy(aurora::BufferCopyPass) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Raster(aurora::FrameRasterPass) override
            {
                ++rasterPasses;
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult Compute(aurora::FrameComputePass) override
            {
                ++computePasses;
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult ClearImage(aurora::ClearImagePass) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Export(aurora::GraphBufferExport) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Export(aurora::GraphImageHandle) override { return aurora::FrameOperationComplete{}; }

            const aurora::FrameBuildInputs &GetInputs() const override { return inputs; }
            std::optional<aurora::FrameRenderTarget> GetOutput(aurora::ViewportId) const override { return std::nullopt; }
            std::optional<aurora::GraphImageHandle>  ResolveViewOutput(aurora::ViewOutputRef) const override { return std::nullopt; }
            std::optional<aurora::GraphImageHandle>  ResolveImage(const aurora::RenderResourceKey &) const override { return std::nullopt; }
            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &) override
            {
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED, "unused"};
            }
            std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::Sampler::Descriptor &) override
            {
                return aurora::SamplerHandle{1u, 1u};
            }
            std::variant<aurora::FrameError, aurora::RasterBufferRange>
            Upload(std::span<const std::byte> data, aurora::BufferUsageFlags, uint64_t) override
            {
                return aurora::RasterBufferRange{aurora::GraphBufferHandle{1u, nextBuf++}, 0u, static_cast<uint64_t>(data.size())};
            }
            std::variant<aurora::FrameError, aurora::RasterUniformBinding>
            WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> data, aurora::ShaderResourceType) override
            {
                return aurora::RasterUniformBinding{
                    set, binding, aurora::RasterBufferRange{aurora::GraphBufferHandle{1u, nextBuf++}, 0u, static_cast<uint64_t>(data.size())}, 0u};
            }

            const aurora::FrameBuildInputs &inputs;
            uint32_t                        nextBuf       = 1u;
            uint32_t                        nextImg       = 1u;
            uint32_t                        rasterPasses  = 0u;
            uint32_t                        computePasses = 0u;
        };

    } // namespace

    TEST(TerrainWorldSwitch, PopulatedToEmptyWorldUnbindsCleanlyAndViewRecreationRecovers)
    {
        ScopedTerrainCompiler compilerScope;
        const auto            shaderFs = MakeVirtualTerrainShaderFiles();

        aurora::ShaderResources shaderRes;
        shaderRes.mode    = aurora::ShaderResourceMode::DEVELOPMENT;
        shaderRes.sources = shaderFs;

        const aurora::RenderFeatureId sceneFeatId{aurora::BuiltinRenderFeatureIndex::RUNTIME_SCENE, 1u};
        const aurora::RenderFeatureId terrainFeatId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("blind.terrain.p1_15");
        TerrainRenderSource           terrainSource(terrainFeatId);

        const aurora::SceneId    scene{0u, 1u};
        const aurora::ViewId     view1{0u, 1u};
        const aurora::ViewId     view2{0u, 2u};
        const aurora::ViewportId vp{0u, 1u};
        const Uuid               worldA     = Uuid::Create();
        const Uuid               worldEmpty = Uuid::Create();

        auto snap                      = std::make_shared<TerrainRenderSnapshot>();
        snap->worldId                  = worldA;
        snap->revision                 = 1u;
        snap->resetAll                 = true;
        snap->meta.tileSize            = 16u;
        snap->meta.resolution          = 2.f;
        snap->meta.tileCountX          = 1u;
        snap->meta.tileCountY          = 1u;
        snap->meta.layerCount          = 4u;
        snap->meta.lodCount            = 1u;
        snap->meta.origin              = Vector3{-16.f, -4.f, -36.f};
        snap->material.preferGpuDriven = false;

        TerrainRenderTileLodData tile;
        tile.coord      = TerrainTileCoord{0, 0};
        tile.lod        = 0u;
        tile.vertexSize = snap->meta.GetLodVertexSize(0u);
        tile.minHeight  = 0.f;
        tile.maxHeight  = 4.f;
        tile.heights.assign(static_cast<size_t>(tile.vertexSize) * static_cast<size_t>(tile.vertexSize), 2.f);
        tile.splatRgba.assign(static_cast<size_t>(tile.vertexSize) * static_cast<size_t>(tile.vertexSize) * 4u, 255u);
        snap->addedOrUpdated.push_back(std::move(tile));
        terrainSource.Submit(snap);

        std::vector<aurora::SceneExtensionSourceView> viewsStorage;
        auto makeSourceCtx = [&](const Uuid &worldId, bool includeView) {
            viewsStorage.clear();
            if (includeView) {
                viewsStorage.push_back(aurora::SceneExtensionSourceView{worldId, vp, Vector3{0.f, 0.f, 0.f}});
            }
            return aurora::SceneExtensionSourceContext{
                .scene     = sceneFeatId,
                .hostEpoch = 1u,
                .renderer  = aurora::RendererInfo{.backend = aurora::API::VULKAN},
                .resources = nullptr,
                .views     = viewsStorage,
                .shaders   = shaderRes,
            };
        };

        auto makePreparedView = [&](aurora::ViewId id) {
            aurora::PreparedViewData pvd;
            pvd.id                  = id;
            pvd.view.scene          = scene;
            pvd.view.output         = vp;
            pvd.view.view           = aurora::RenderIdentityMatrix();
            pvd.view.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
            pvd.view.cameraPosition = Vector3{0.f, 0.f, 0.f};
            return pvd;
        };

        MockTerrainPrepareContext prepCtx;
        auto runPrepare = [&](TerrainRenderFeature &feat, uint64_t seq, std::optional<aurora::ViewId> activeView, const aurora::FramePacket &pkt) {
            prepCtx.frame                 = std::make_shared<aurora::PreparedFrame>();
            prepCtx.frame->packetSequence = seq;
            prepCtx.frame->extensions     = pkt.extensions;
            if (activeView.has_value()) {
                prepCtx.frame->views.push_back(makePreparedView(*activeView));
            }
            prepCtx.inputs.prepared = prepCtx.frame;
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feat.OnPrepare(prepCtx)));
            feat.OnFrameCommitted(seq);
        };

        // Frame 1: bind viewport to worldA -> terrain registers and WantsBuildWithoutPayload becomes true.
        aurora::FramePacket pkt1;
        pkt1.sequence = 1u;
        ASSERT_FALSE(terrainSource.Append(pkt1, makeSourceCtx(worldA, true)).has_value());
        ASSERT_EQ(pkt1.extensions.size(), 1u);
        const auto feature = terrainSource.GetFeature();
        ASSERT_NE(feature, nullptr);
        runPrepare(*feature, 1u, view1, pkt1);
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));
        EXPECT_EQ(feature->GetStats().residentTileLods, 1u);

        // Frame 2: idle steady state on worldA emits zero payload yet keeps viewport bound.
        aurora::FramePacket pkt2;
        pkt2.sequence = 2u;
        ASSERT_FALSE(terrainSource.Append(pkt2, makeSourceCtx(worldA, true)).has_value());
        EXPECT_TRUE(pkt2.extensions.empty());
        runPrepare(*feature, 2u, view1, pkt2);
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));

        // Frame 3: switch viewport to worldEmpty -> lightweight unbind emitted, zero ghost draws!
        aurora::FramePacket pkt3;
        pkt3.sequence = 3u;
        ASSERT_FALSE(terrainSource.Append(pkt3, makeSourceCtx(worldEmpty, true)).has_value());
        ASSERT_EQ(pkt3.extensions.size(), 1u);
        EXPECT_FALSE(feature->Validate(pkt3.extensions[0]).has_value());
        const auto *unbindSnap = aurora::CastExtensionSnapshot<TerrainFrameSnapshot>(pkt3.extensions[0].snapshot);
        ASSERT_NE(unbindSnap, nullptr);
        EXPECT_TRUE(unbindSnap->unbindViewport);
        runPrepare(*feature, 3u, view1, pkt3);
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));

        // Unbound viewport must submit zero compute/raster passes and increment zero draw frame counters.
        {
            const uint64_t       framesBeforeEmpty = feature->GetStats().cpuFallbackFrames + feature->GetStats().gpuDrivenFrames;
            AuditingBuildContext buildCtx(prepCtx.inputs);
            aurora::SceneStageViewContext viewStage{prepCtx.frame->views.front()};
            viewStage.color  = aurora::GraphImageHandle{100u};
            viewStage.depth  = aurora::GraphImageHandle{101u};
            viewStage.extent = aurora::Extent2D{64u, 64u};
            aurora::FrameExtensionPayload emptyPayload;
            emptyPayload.feature = feature->GetName();
            emptyPayload.outputs = {vp};
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
                feature->OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, buildCtx, viewStage, emptyPayload)));
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
                feature->OnBuildStage(aurora::RenderStage::OPAQUE, buildCtx, viewStage, emptyPayload)));
            EXPECT_EQ(buildCtx.computePasses, 0u);
            EXPECT_EQ(buildCtx.rasterPasses, 0u);
            EXPECT_EQ(feature->GetStats().cpuFallbackFrames + feature->GetStats().gpuDrivenFrames, framesBeforeEmpty);
        }

        // Frame 4: steady state on worldEmpty emits 0 payloads and remains unbound.
        aurora::FramePacket pkt4;
        pkt4.sequence = 4u;
        ASSERT_FALSE(terrainSource.Append(pkt4, makeSourceCtx(worldEmpty, true)).has_value());
        EXPECT_TRUE(pkt4.extensions.empty());
        runPrepare(*feature, 4u, view1, pkt4);
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));

        // Frame 5: switch back to worldA -> re-binds cleanly.
        aurora::FramePacket pkt5;
        pkt5.sequence = 5u;
        ASSERT_FALSE(terrainSource.Append(pkt5, makeSourceCtx(worldA, true)).has_value());
        ASSERT_FALSE(pkt5.extensions.empty());
        runPrepare(*feature, 5u, view1, pkt5);
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));

        // Frame 6a: view disappears from prepared->views without payload -> OnPrepare prunes stale viewportWorlds.
        {
            aurora::FramePacket emptyPkt;
            emptyPkt.sequence = 6u;
            runPrepare(*feature, 6u, std::nullopt, emptyPkt);
            EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));
        }

        // Frame 6b: source observes view destroyed on vp and notifies feature.
        {
            aurora::FramePacket pkt6;
            pkt6.sequence = 7u;
            ASSERT_FALSE(terrainSource.Append(pkt6, makeSourceCtx(worldA, false)).has_value());
            feature->OnViewDestroyed(view1);
            runPrepare(*feature, 7u, std::nullopt, pkt6);
            EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));
        }

        // Frame 7: recreate view2 on the same output vp bound to worldA -> recovers rendering cleanly!
        {
            aurora::FramePacket pkt7;
            pkt7.sequence = 8u;
            ASSERT_FALSE(terrainSource.Append(pkt7, makeSourceCtx(worldA, true)).has_value());
            ASSERT_FALSE(pkt7.extensions.empty());
            runPrepare(*feature, 8u, view2, pkt7);
            EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));
            EXPECT_EQ(feature->GetStats().residentTileLods, 1u);
        }

        // Frame 8: steady state on recreated view2 returns to zero idle payload.
        {
            aurora::FramePacket pkt8;
            pkt8.sequence = 9u;
            ASSERT_FALSE(terrainSource.Append(pkt8, makeSourceCtx(worldA, true)).has_value());
            EXPECT_TRUE(pkt8.extensions.empty());
            runPrepare(*feature, 9u, view2, pkt8);
            EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));
        }

        feature->OnRetired();
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));
        EXPECT_EQ(feature->GetStats().residentTileLods, 0u);
    }

} // namespace sky::terrain::blind_test
