// Stage 4 blind tests for zero-copy TerrainRenderSnapshot decoding, idle heartbeat omission,
// WantsBuildWithoutPayload lifecycle, and final-tile unload GPU cleanup.

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainRenderFeature.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::terrain;

static_assert(std::is_same_v<decltype(DecodeTerrainRenderPayload(std::declval<const aurora::FrameExtensionPayload &>())),
                             std::variant<aurora::RendererError, const TerrainRenderSnapshot *>>);

namespace {

    constexpr aurora::SceneExtensionTypeId kForeignTerrainSnapId =
        aurora::MakeSceneExtensionTypeId("stage4.terrain.ForeignSnapshot");

    struct ForeignTerrainSnapshot final : aurora::SceneExtensionSnapshot<ForeignTerrainSnapshot, kForeignTerrainSnapId> {
        uint32_t dummy = 1u;
    };

    TerrainMeta MakeTestMeta(uint32_t tileSize = 16u, uint32_t lodCount = 2u)
    {
        TerrainMeta meta{};
        meta.tileSize     = tileSize;
        meta.resolution   = 1.f;
        meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        meta.heightScale  = 1.f;
        meta.heightOffset = 0.f;
        meta.tileCountX   = 4u;
        meta.tileCountY   = 4u;
        meta.layerCount   = 4u;
        meta.lodCount     = lodCount;
        return meta;
    }

    TerrainRenderTileLodData MakeTile(const TerrainMeta &meta, int32_t tx, int32_t ty, uint32_t lod, float h = 12.f)
    {
        TerrainRenderTileLodData tile{};
        tile.coord      = {tx, ty};
        tile.lod        = lod;
        tile.vertexSize = meta.GetLodVertexSize(lod);
        tile.minHeight  = h;
        tile.maxHeight  = h + 4.f;
        const size_t count = static_cast<size_t>(tile.vertexSize) * tile.vertexSize;
        tile.heights.assign(count, h);
        tile.splatRgba.assign(count * 4u, 64u);
        return tile;
    }

    std::shared_ptr<aurora::ShaderFileSystem> MakeVirtualTerrainShaderFiles()
    {
        auto fs = std::make_shared<aurora::ShaderFileSystem>();
        fs->AddVirtualFile("terrain/TerrainClipmap.slang", "// stage4 mock terrain clipmap shader\n");
        fs->AddVirtualFile("terrain/TerrainClipmap.slang.json", R"({"entries":["VSMain","FSMain","FSDepth"],"variants":[]})");
        fs->AddVirtualFile("terrain/TerrainCull.slang", "// stage4 mock terrain cull shader\n");
        fs->AddVirtualFile("terrain/TerrainCull.slang.json", R"({"entries":["CSResetArgs","CSCullBlocks"],"variants":[]})");
        return fs;
    }

    class MockTerrainShaderCompiler final : public aurora::IShaderCompiler {
    public:
        aurora::ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"stage4-terrain-mock", "1", 1u, aurora::ShaderReflection::kProtocolVersion, 0u};
        }
        bool InspectVariants(const aurora::ShaderCompileDesc &, std::vector<aurora::ShaderVariantBinding> &, std::string &) override
        {
            return true;
        }
        bool Compile(const aurora::ShaderCompileDesc &desc, aurora::ShaderCompileResult &out) override
        {
            static const std::array<uint8_t, 20> kMinimalSpirv = {
                3u, 2u, 35u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
            out                       = {};
            out.identity              = {.sourcePath  = desc.sourcePath,
                                         .sourceEntry = desc.entry,
                                         .nativeEntry = desc.entry,
                                         .stage       = desc.stage,
                                         .sourceHash  = desc.sourceHash,
                                         .variantHash = desc.variantHash,
                                         .layoutFp    = desc.layoutFp,
                                         .schemaFp    = desc.schemaFp,
                                         .environment = desc.environment,
                                         .producer    = GetProducerIdentity()};
            out.reflection.kind       = aurora::ShaderReflectionKind::STAGE;
            out.reflection.complete   = true;
            out.reflection.stages     = aurora::ShaderStageFlags(desc.stage);
            out.reflection.bindingModel = aurora::ShaderBindingModel::VULKAN_DESCRIPTORS;
            out.data.assign(kMinimalSpirv.begin(), kMinimalSpirv.end());
            return aurora::SealShaderArtifact(out, out.errorInfo);
        }
    };

    struct ScopedTerrainCompiler {
        MockTerrainShaderCompiler compiler;
        aurora::IShaderCompiler  *previous     = aurora::ShaderCompilerFactory::Get().GetCompiler();
        bool                      prevMemCache = aurora::ShaderCacheService::Get().IsMemoryOnlyCacheEnabled();

        ScopedTerrainCompiler()
        {
            aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
            aurora::ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~ScopedTerrainCompiler()
        {
            aurora::ShaderCompilerFactory::Get().Register(previous);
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
        const aurora::FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }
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
            bd.size   = desc.size;
            bd.usage  = desc.usage;
            bd.memory = desc.memory;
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

        std::shared_ptr<aurora::PreparedFrame>                                       frame;
        aurora::FrameBuildInputs                                                     inputs;
        uint32_t                                                                     nextShaderId = 1u;
        uint32_t                                                                     nextBufferId = 1u;
        std::map<uint32_t, std::shared_ptr<const aurora::ShaderReflection>>          liveShaders;
        std::map<uint32_t, std::pair<aurora::BackendBufferDesc, std::vector<uint8_t>>> liveBuffers;
    };

} // namespace

TEST(Stage4TerrainZeroCopyAndLeakTest, DecodeReturnsZeroCopyPointerAndRejectsBytesOnlyAndInvalidPayloads)
{
    const TerrainMeta        meta = MakeTestMeta();
    const aurora::ViewportId vp{0u, 1u};

    TerrainRenderSnapshot snap{};
    snap.worldId  = Uuid::Create();
    snap.revision = 5u;
    snap.resetAll = true;
    snap.meta     = meta;
    snap.addedOrUpdated.push_back(MakeTile(meta, 0, 0, 0u, 15.f));
    snap.addedOrUpdated.push_back(MakeTile(meta, 1, 0, 1u, 22.f));

    const auto encoded = EncodeTerrainRenderSnapshot(snap, vp);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);
    EXPECT_TRUE(payload.bytes.empty());
    ASSERT_NE(payload.snapshot, nullptr);

    // Consecutive decodes must return the exact same non-owning pointer directly into TerrainFrameSnapshot::data.
    const auto dec1 = DecodeTerrainRenderPayload(payload);
    const auto dec2 = DecodeTerrainRenderPayload(payload);
    ASSERT_TRUE(std::holds_alternative<const TerrainRenderSnapshot *>(dec1));
    ASSERT_TRUE(std::holds_alternative<const TerrainRenderSnapshot *>(dec2));
    const TerrainRenderSnapshot *ptr1 = std::get<const TerrainRenderSnapshot *>(dec1);
    const TerrainRenderSnapshot *ptr2 = std::get<const TerrainRenderSnapshot *>(dec2);
    ASSERT_NE(ptr1, nullptr);
    EXPECT_EQ(ptr1, ptr2);

    const auto *wrapper = aurora::CastExtensionSnapshot<TerrainFrameSnapshot>(payload.snapshot);
    ASSERT_NE(wrapper, nullptr);
    EXPECT_EQ(ptr1, &wrapper->data);
    ASSERT_EQ(ptr1->addedOrUpdated.size(), 2u);
    EXPECT_EQ(ptr1->addedOrUpdated[0].heights.data(), wrapper->data.addedOrUpdated[0].heights.data());
    EXPECT_EQ(ptr1->addedOrUpdated[0].splatRgba.data(), wrapper->data.addedOrUpdated[0].splatRgba.data());

    TerrainRenderFeature feature;
    EXPECT_FALSE(feature.Validate(payload).has_value());

    // Legacy .bytes-only payload (null .snapshot) must be rejected cleanly without crashing.
    aurora::FrameExtensionPayload bytesOnly{};
    bytesOnly.feature = Name("terrain");
    bytesOnly.outputs = {vp};
    bytesOnly.bytes.assign(64u, 0x33u);
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeTerrainRenderPayload(bytesOnly)));
    EXPECT_TRUE(feature.Validate(bytesOnly).has_value());

    // Empty payload (null snapshot and empty bytes) rejected cleanly.
    aurora::FrameExtensionPayload empty{};
    empty.feature = Name("terrain");
    empty.outputs = {vp};
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeTerrainRenderPayload(empty)));
    EXPECT_TRUE(feature.Validate(empty).has_value());

    // Foreign snapshot type ID rejected cleanly.
    aurora::FrameExtensionPayload foreign{};
    foreign.feature  = Name("terrain");
    foreign.outputs  = {vp};
    foreign.snapshot = std::make_shared<ForeignTerrainSnapshot>();
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeTerrainRenderPayload(foreign)));
    EXPECT_TRUE(feature.Validate(foreign).has_value());

    // Missing output viewport rejected by Validate().
    aurora::FrameExtensionPayload noOutput = payload;
    noOutput.outputs.clear();
    EXPECT_TRUE(feature.Validate(noOutput).has_value());

    // Corrupted tile heights length or non-finite height rejected cleanly.
    TerrainRenderSnapshot badHeights = snap;
    badHeights.addedOrUpdated[0].heights.pop_back();
    const auto badLenRes = EncodeTerrainRenderSnapshot(badHeights, vp);
    if (std::holds_alternative<aurora::FrameExtensionPayload>(badLenRes)) {
        EXPECT_TRUE(feature.Validate(std::get<aurora::FrameExtensionPayload>(badLenRes)).has_value());
    } else {
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(badLenRes));
    }

    TerrainRenderSnapshot nanHeight = snap;
    nanHeight.addedOrUpdated[0].heights[0] = std::numeric_limits<float>::quiet_NaN();
    const auto nanRes = EncodeTerrainRenderSnapshot(nanHeight, vp);
    if (std::holds_alternative<aurora::FrameExtensionPayload>(nanRes)) {
        EXPECT_TRUE(feature.Validate(std::get<aurora::FrameExtensionPayload>(nanRes)).has_value());
    } else {
        EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(nanRes));
    }
}

TEST(Stage4TerrainZeroCopyAndLeakTest, OmitsIdleHeartbeatAndFlushesFinalUnloadedTileFromGpuAtlas)
{
    ScopedTerrainCompiler compilerScope;

    const TerrainMeta        meta      = MakeTestMeta();
    const Uuid               worldId   = Uuid::Create();
    const aurora::ViewportId vp0{0u, 1u};
    const aurora::ViewportId otherVp{9u, 1u};

    TerrainRenderSource source({aurora::BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
    auto                shaderFs = MakeVirtualTerrainShaderFiles();

    aurora::SceneExtensionSourceView    view{worldId, vp0, Vector3{16.f, 20.f, 16.f}};
    aurora::SceneExtensionSourceContext ctx{};
    ctx.scene                = {0u, 1u};
    ctx.hostEpoch            = 1u;
    ctx.renderer             = aurora::RendererInfo{.backend = aurora::API::VULKAN};
    ctx.views                = std::span(&view, 1u);
    ctx.shaders.sources      = shaderFs;

    // Frame 1: load 2 tiles -> emits initial delta payload with zero .bytes.
    {
        auto s1      = std::make_shared<TerrainRenderSnapshot>();
        s1->worldId  = worldId;
        s1->revision = 1u;
        s1->resetAll = true;
        s1->meta     = meta;
        s1->addedOrUpdated.push_back(MakeTile(meta, 0, 0, 0u, 10.f));
        s1->addedOrUpdated.push_back(MakeTile(meta, 1, 0, 0u, 14.f));
        source.Submit(s1);
    }

    aurora::FramePacket pkt1;
    pkt1.sequence = 1u;
    ASSERT_FALSE(source.Append(pkt1, ctx).has_value());
    ASSERT_EQ(pkt1.featureCommands.size(), 1u);
    ASSERT_EQ(pkt1.extensions.size(), 1u);
    EXPECT_TRUE(pkt1.extensions[0].bytes.empty());
    ASSERT_NE(pkt1.extensions[0].snapshot, nullptr);

    auto feature = source.GetFeature();
    ASSERT_NE(feature, nullptr);
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));

    MockTerrainPrepareContext prepCtx;
    prepCtx.frame->packetSequence = 1u;
    prepCtx.frame->extensions     = pkt1.extensions;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(1u);
    EXPECT_EQ(feature->GetStats().residentTileLods, 2u);
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(otherVp));

    // Frame 2: steady-state unchanged tiles on same viewport -> emits ZERO extensions (omits idle heartbeat).
    aurora::FramePacket pkt2;
    pkt2.sequence = 2u;
    ASSERT_FALSE(source.Append(pkt2, ctx).has_value());
    EXPECT_TRUE(pkt2.featureCommands.empty());
    EXPECT_TRUE(pkt2.extensions.empty());
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_EQ(feature->GetStats().residentTileLods, 2u);

    // Frame 3: partial unload (1 of 2 tiles) -> emits removal delta; atlas drops to 1 resident tile.
    {
        auto s2      = std::make_shared<TerrainRenderSnapshot>();
        s2->worldId  = worldId;
        s2->revision = 2u;
        s2->resetAll = false;
        s2->meta     = meta;
        s2->removed.push_back(TerrainTileLodRef{{0, 0}, 0u});
        source.Submit(s2);
    }
    aurora::FramePacket pkt3;
    pkt3.sequence = 3u;
    ASSERT_FALSE(source.Append(pkt3, ctx).has_value());
    ASSERT_EQ(pkt3.extensions.size(), 1u);
    EXPECT_TRUE(pkt3.extensions[0].bytes.empty());
    {
        const auto dec = DecodeTerrainRenderPayload(pkt3.extensions[0]);
        ASSERT_TRUE(std::holds_alternative<const TerrainRenderSnapshot *>(dec));
        const auto *snap = std::get<const TerrainRenderSnapshot *>(dec);
        ASSERT_EQ(snap->removed.size(), 1u);
        EXPECT_EQ(snap->removed[0].coord, (TerrainTileCoord{0, 0}));
        EXPECT_EQ(snap->removed[0].lod, 0u);
        EXPECT_TRUE(snap->addedOrUpdated.empty());
    }
    prepCtx.frame->packetSequence = 3u;
    prepCtx.frame->extensions     = pkt3.extensions;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(3u);
    EXPECT_EQ(feature->GetStats().residentTileLods, 1u);
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));

    // Frame 4: steady state after partial unload emits ZERO extensions.
    aurora::FramePacket pkt4;
    pkt4.sequence = 4u;
    ASSERT_FALSE(source.Append(pkt4, ctx).has_value());
    EXPECT_TRUE(pkt4.extensions.empty());

    // Frame 5: FINAL-TILE UNLOAD (resident.empty() && !pendingRemoved.empty()) -> MUST emit final removal delta.
    {
        auto s3      = std::make_shared<TerrainRenderSnapshot>();
        s3->worldId  = worldId;
        s3->revision = 3u;
        s3->resetAll = false;
        s3->meta     = meta;
        s3->removed.push_back(TerrainTileLodRef{{1, 0}, 0u});
        source.Submit(s3);
    }
    aurora::FramePacket pkt5;
    pkt5.sequence = 5u;
    ASSERT_FALSE(source.Append(pkt5, ctx).has_value());
    ASSERT_EQ(pkt5.extensions.size(), 1u);
    EXPECT_TRUE(pkt5.extensions[0].bytes.empty());
    {
        const auto dec = DecodeTerrainRenderPayload(pkt5.extensions[0]);
        ASSERT_TRUE(std::holds_alternative<const TerrainRenderSnapshot *>(dec));
        const auto *snap = std::get<const TerrainRenderSnapshot *>(dec);
        ASSERT_EQ(snap->removed.size(), 1u);
        EXPECT_EQ(snap->removed[0].coord, (TerrainTileCoord{1, 0}));
        EXPECT_EQ(snap->removed[0].lod, 0u);
        EXPECT_TRUE(snap->addedOrUpdated.empty());
    }

    prepCtx.frame->packetSequence = 5u;
    prepCtx.frame->extensions     = pkt5.extensions;
    const size_t buffersBeforeFinalUnload = prepCtx.liveBuffers.size();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(5u);
    EXPECT_EQ(feature->GetStats().residentTileLods, 0u);
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    // Unloading the final tile must destroy the world's persistent tile-table GPU buffer cleanly.
    EXPECT_LT(prepCtx.liveBuffers.size(), buffersBeforeFinalUnload);

    // Frames 6..7: subsequent idle frames after all tiles unloaded emit ZERO extensions.
    for (uint64_t seq = 6u; seq <= 7u; ++seq) {
        aurora::FramePacket idle;
        idle.sequence = seq;
        ASSERT_FALSE(source.Append(idle, ctx).has_value());
        EXPECT_TRUE(idle.extensions.empty()) << "spurious extension at seq=" << seq;
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    }

    feature->OnRetired();
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_EQ(feature->GetStats().residentTileLods, 0u);
}

TEST(Stage4TerrainZeroCopyAndLeakTest, NewViewportReceivesBindingThenReturnsToZeroIdleExtensions)
{
    ScopedTerrainCompiler compilerScope;

    const TerrainMeta        meta    = MakeTestMeta();
    const Uuid               worldId = Uuid::Create();
    const aurora::ViewportId vp0{0u, 1u};
    const aurora::ViewportId vp1{1u, 1u};

    TerrainRenderSource source({aurora::BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 2u});
    auto                shaderFs = MakeVirtualTerrainShaderFiles();

    auto s1      = std::make_shared<TerrainRenderSnapshot>();
    s1->worldId  = worldId;
    s1->revision = 1u;
    s1->resetAll = true;
    s1->meta     = meta;
    s1->addedOrUpdated.push_back(MakeTile(meta, 0, 0, 0u, 8.f));
    source.Submit(s1);

    std::vector<aurora::SceneExtensionSourceView> views{{worldId, vp0, Vector3{0.f, 10.f, 0.f}}};
    aurora::SceneExtensionSourceContext           ctx{};
    ctx.scene           = {0u, 1u};
    ctx.hostEpoch       = 1u;
    ctx.renderer        = aurora::RendererInfo{.backend = aurora::API::VULKAN};
    ctx.views           = views;
    ctx.shaders.sources = shaderFs;

    MockTerrainPrepareContext prepCtx;
    aurora::FramePacket       pkt1;
    pkt1.sequence = 1u;
    ASSERT_FALSE(source.Append(pkt1, ctx).has_value());
    ASSERT_EQ(pkt1.extensions.size(), 1u);
    auto feature = source.GetFeature();
    ASSERT_NE(feature, nullptr);
    prepCtx.frame->packetSequence = 1u;
    prepCtx.frame->extensions     = pkt1.extensions;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(1u);
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp1));

    // Attach second viewport vp1 observing the same world -> emits payload binding vp1.
    views.push_back({worldId, vp1, Vector3{5.f, 10.f, 5.f}});
    ctx.views = views;
    aurora::FramePacket pkt2;
    pkt2.sequence = 2u;
    ASSERT_FALSE(source.Append(pkt2, ctx).has_value());
    ASSERT_FALSE(pkt2.extensions.empty());
    prepCtx.frame->packetSequence = 2u;
    prepCtx.frame->extensions     = pkt2.extensions;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(2u);
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp1));

    // Subsequent steady-state frame with both bound viewports emits ZERO extensions.
    aurora::FramePacket pkt3;
    pkt3.sequence = 3u;
    ASSERT_FALSE(source.Append(pkt3, ctx).has_value());
    EXPECT_TRUE(pkt3.extensions.empty());

    feature->OnRetired();
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp1));
}
