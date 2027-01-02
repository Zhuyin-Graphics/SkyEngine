// Stage 4 blind tests for zero-copy VegetationRenderSnapshot decoding, idle heartbeat omission,
// WantsBuildWithoutPayload lifecycle, and final-cell unload GPU cleanup.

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
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/adaptor/VegetationRenderFeature.h>
#include <vegetation/adaptor/VegetationRenderSource.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::vegetation;

static_assert(std::is_same_v<decltype(DecodeVegetationRenderPayload(std::declval<const aurora::FrameExtensionPayload &>())),
                             std::variant<aurora::RendererError, const VegetationRenderSnapshot *>>);

namespace {

    constexpr aurora::SceneExtensionTypeId kForeignVegSnapId =
        aurora::MakeSceneExtensionTypeId("stage4.vegetation.ForeignSnapshot");

    struct ForeignVegetationSnapshot final : aurora::SceneExtensionSnapshot<ForeignVegetationSnapshot, kForeignVegSnapId> {
        uint32_t dummy = 2u;
    };

    VegetationRenderCell MakeVegetationCell(int32_t cx, int32_t cy, uint32_t instanceCount = 3u)
    {
        VegetationRenderCell cell{};
        cell.cellX        = cx;
        cell.cellY        = cy;
        const float x0    = static_cast<float>(cx) * 32.f;
        const float z0    = static_cast<float>(cy) * 32.f;
        cell.bounds       = AABB(Vector3(x0, 0.f, z0), Vector3(x0 + 32.f, 4.f, z0 + 32.f));
        cell.densityScale = 1.f;
        for (uint32_t i = 0u; i < instanceCount; ++i) {
            cell.instances.push_back(VegetationInstance{
                Vector3(x0 + 2.f + static_cast<float>(i) * 4.f, 1.f, z0 + 6.f),
                static_cast<float>(i) * 30.f,
                1.f,
                0u,
                i % 4u,
            });
        }
        return cell;
    }

    std::shared_ptr<aurora::ShaderFileSystem> MakeVirtualVegetationShaderFiles()
    {
        auto fs = std::make_shared<aurora::ShaderFileSystem>();
        fs->AddVirtualFile("vegetation/VegetationFoliage.slang", "// stage4 mock vegetation foliage shader\n");
        fs->AddVirtualFile("vegetation/VegetationFoliage.slang.json",
                           R"({"entries":["VSMain","FSMain","FSDepth"],"sources":[],"variants":[]})");
        fs->AddVirtualFile("vegetation/VegetationCull.slang", "// stage4 mock vegetation cull shader\n");
        fs->AddVirtualFile("vegetation/VegetationCull.slang.json",
                           R"({"entries":["CSResetVegetationArgs","CSPopulateAndCullVegetation"],"sources":[],"variants":[]})");
        return fs;
    }

    class MockVegetationShaderCompiler final : public aurora::IShaderCompiler {
    public:
        aurora::ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"stage4-veg-mock", "1", 1u, aurora::ShaderReflection::kProtocolVersion, 0u};
        }
        bool InspectVariants(const aurora::ShaderCompileDesc &, std::vector<aurora::ShaderVariantBinding> &, std::string &) override
        {
            return true;
        }
        bool Compile(const aurora::ShaderCompileDesc &desc, aurora::ShaderCompileResult &out) override
        {
            static const std::array<uint8_t, 20> kMinimalSpirv = {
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

    struct ScopedVegetationCompiler {
        MockVegetationShaderCompiler compiler;
        aurora::IShaderCompiler     *previous     = aurora::ShaderCompilerFactory::Get().GetCompiler();
        bool                         prevMemCache = aurora::ShaderCacheService::Get().IsMemoryOnlyCacheEnabled();

        ScopedVegetationCompiler()
        {
            aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
            aurora::ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~ScopedVegetationCompiler()
        {
            aurora::ShaderCompilerFactory::Get().Register(previous);
            aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(prevMemCache);
        }
    };

    class MockVegetationPrepareContext final : public aurora::FrameFeaturePrepareContext {
    public:
        MockVegetationPrepareContext()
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

        std::shared_ptr<aurora::PreparedFrame>                                         frame;
        aurora::FrameBuildInputs                                                       inputs;
        uint32_t                                                                       nextShaderId = 1u;
        uint32_t                                                                       nextBufferId = 1u;
        std::map<uint32_t, std::shared_ptr<const aurora::ShaderReflection>>            liveShaders;
        std::map<uint32_t, std::pair<aurora::BackendBufferDesc, std::vector<uint8_t>>> liveBuffers;
    };

    Matrix4 MakeVegLookAt(const Vector3 &eye, const Vector3 &target, const Vector3 &up)
    {
        Vector3 z = eye - target;
        z.Normalize();
        Vector3 x = up.Cross(z);
        x.Normalize();
        Vector3 y = z.Cross(x);

        Matrix4 view = Matrix4::Identity();
        view[0]      = Vector4(x.x, y.x, z.x, 0.f);
        view[1]      = Vector4(x.y, y.y, z.y, 0.f);
        view[2]      = Vector4(x.z, y.z, z.z, 0.f);
        view[3]      = Vector4(-x.Dot(eye), -y.Dot(eye), -z.Dot(eye), 1.f);
        return view;
    }

    Matrix4 MakeVegPerspective(float fovYDeg, float aspect, float nearZ, float farZ)
    {
        const float f   = 1.f / std::tan(fovYDeg * 3.14159265f / 360.f);
        Matrix4     out = {};
        out[0][0]       = f / aspect;
        out[1][1]       = f;
        out[2][2]       = farZ / (nearZ - farZ);
        out[2][3]       = -1.f;
        out[3][2]       = (nearZ * farZ) / (nearZ - farZ);
        return out;
    }

    class MockVegetationBuildContext final : public aurora::FrameGraphBuildContext {
    public:
        explicit MockVegetationBuildContext(const aurora::FrameBuildInputs &inInputs) : inputs(inInputs) {}

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            return aurora::GraphBufferHandle{1u, nextHandle++};
        }
        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &) override
        {
            return aurora::GraphImageHandle{1u, nextHandle++};
        }
        std::variant<aurora::FrameError, aurora::FramePersistentBuffer>
        CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
        {
            const aurora::BufferHandle handle{nextHandle++, 1u};
            const uint32_t             idx = handle.index;
            livePersistentBuffers->insert(idx);
            std::weak_ptr<std::set<uint32_t>> weakLive = livePersistentBuffers;
            std::shared_ptr<void>             owner(new uint32_t(idx), [weakLive](uint32_t *p) {
                if (auto live = weakLive.lock()) {
                    live->erase(*p);
                }
                delete p;
            });
            return MakePersistentBuffer(handle, desc, std::move(owner));
        }
        std::variant<aurora::FrameError, aurora::FrameImportedBuffer>
        ImportPersistentBuffer(const aurora::FramePersistentBuffer &buffer, aurora::CopyBufferState) override
        {
            const uint32_t ghIdx   = nextHandle++;
            const bool     init    = initializedBuffers.contains(buffer.GetHandle().index);
            importedBuffers[ghIdx] = buffer.GetHandle();
            return aurora::FrameImportedBuffer{aurora::GraphBufferHandle{1u, ghIdx}, init};
        }
        aurora::FrameOperationResult Copy(aurora::BufferCopyPass pass) override
        {
            if (const auto it = importedBuffers.find(pass.destination.index); it != importedBuffers.end()) {
                initializedBuffers.insert(it->second.index);
            }
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Raster(aurora::FrameRasterPass) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Compute(aurora::FrameComputePass) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult ClearImage(aurora::ClearImagePass) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Export(aurora::GraphBufferExport) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Export(aurora::GraphImageHandle) override { return aurora::FrameOperationComplete{}; }

        const aurora::FrameBuildInputs          &GetInputs() const override { return inputs; }
        std::optional<aurora::FrameRenderTarget> GetOutput(aurora::ViewportId) const override { return std::nullopt; }
        std::optional<aurora::GraphImageHandle>  ResolveViewOutput(aurora::ViewOutputRef) const override { return std::nullopt; }
        std::optional<aurora::GraphImageHandle>  ResolveImage(const aurora::RenderResourceKey &) const override { return std::nullopt; }
        std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &) override
        {
            return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED, "unused"};
        }
        std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::Sampler::Descriptor &) override
        {
            return aurora::SamplerHandle{nextHandle++, 1u};
        }
        std::variant<aurora::FrameError, aurora::RasterBufferRange>
        Upload(std::span<const std::byte> data, aurora::BufferUsageFlags, uint64_t) override
        {
            return aurora::RasterBufferRange{aurora::GraphBufferHandle{1u, nextHandle++}, 0u, static_cast<uint64_t>(data.size())};
        }
        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> data, aurora::ShaderResourceType) override
        {
            return aurora::RasterUniformBinding{
                set, binding, aurora::RasterBufferRange{aurora::GraphBufferHandle{1u, nextHandle++}, 0u, static_cast<uint64_t>(data.size())}, 0u};
        }

        const aurora::FrameBuildInputs          &inputs;
        uint32_t                                 nextHandle            = 1u;
        std::shared_ptr<std::set<uint32_t>>      livePersistentBuffers = std::make_shared<std::set<uint32_t>>();
        std::set<uint32_t>                       initializedBuffers;
        std::map<uint32_t, aurora::BufferHandle> importedBuffers;
    };

} // namespace

TEST(Stage4VegetationZeroCopyAndLeakTest, DecodeReturnsZeroCopyPointerAndRejectsBytesOnlyAndForeign)
{
    const aurora::ViewportId vp{0u, 1u};

    VegetationRenderSnapshot snap{};
    snap.worldId       = Uuid::Create();
    snap.revision      = 3u;
    snap.resetAll      = true;
    snap.wind.strength = 0.8f;
    snap.interactors.push_back(VegetationInteractor{Vector3{4.f, 1.f, 4.f}, 2.f, 1.f});
    snap.addedOrUpdated.push_back(MakeVegetationCell(0, 0, 5u));
    snap.addedOrUpdated.push_back(MakeVegetationCell(1, 0, 4u));

    const auto encoded = EncodeVegetationRenderSnapshot(snap, vp);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);
    EXPECT_TRUE(payload.bytes.empty());
    ASSERT_NE(payload.snapshot, nullptr);

    // Consecutive DecodeVegetationRenderPayload calls return identical non-owning pointer into VegetationFrameSnapshot::data.
    const auto dec1 = DecodeVegetationRenderPayload(payload);
    const auto dec2 = DecodeVegetationRenderPayload(payload);
    ASSERT_TRUE(std::holds_alternative<const VegetationRenderSnapshot *>(dec1));
    ASSERT_TRUE(std::holds_alternative<const VegetationRenderSnapshot *>(dec2));
    const VegetationRenderSnapshot *ptr1 = std::get<const VegetationRenderSnapshot *>(dec1);
    const VegetationRenderSnapshot *ptr2 = std::get<const VegetationRenderSnapshot *>(dec2);
    ASSERT_NE(ptr1, nullptr);
    EXPECT_EQ(ptr1, ptr2);

    const auto *wrapper = aurora::CastExtensionSnapshot<VegetationFrameSnapshot>(payload.snapshot);
    ASSERT_NE(wrapper, nullptr);
    EXPECT_EQ(ptr1, &wrapper->data);
    ASSERT_EQ(ptr1->addedOrUpdated.size(), 2u);
    EXPECT_EQ(ptr1->addedOrUpdated[0].instances.data(), wrapper->data.addedOrUpdated[0].instances.data());

    VegetationRenderFeature feature;
    EXPECT_FALSE(feature.Validate(payload).has_value());

    // Legacy .bytes-only payload (null .snapshot) rejected cleanly.
    aurora::FrameExtensionPayload bytesOnly{};
    bytesOnly.feature = Name("vegetation");
    bytesOnly.outputs = {vp};
    bytesOnly.bytes.assign(64u, 0x44u);
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeVegetationRenderPayload(bytesOnly)));
    EXPECT_TRUE(feature.Validate(bytesOnly).has_value());

    // Empty payload rejected cleanly.
    aurora::FrameExtensionPayload empty{};
    empty.feature = Name("vegetation");
    empty.outputs = {vp};
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeVegetationRenderPayload(empty)));
    EXPECT_TRUE(feature.Validate(empty).has_value());

    // Foreign snapshot type ID rejected cleanly.
    aurora::FrameExtensionPayload foreign{};
    foreign.feature  = Name("vegetation");
    foreign.outputs  = {vp};
    foreign.snapshot = std::make_shared<ForeignVegetationSnapshot>();
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeVegetationRenderPayload(foreign)));
    EXPECT_TRUE(feature.Validate(foreign).has_value());

    // Missing output rejected by Validate().
    aurora::FrameExtensionPayload noOutput = payload;
    noOutput.outputs.clear();
    EXPECT_TRUE(feature.Validate(noOutput).has_value());
}

TEST(Stage4VegetationZeroCopyAndLeakTest, OmitsIdleHeartbeatAndFlushesFinalUnloadedCellFromGpuState)
{
    ScopedVegetationCompiler compilerScope;

    const Uuid               worldId = Uuid::Create();
    const aurora::ViewportId vp0{0u, 1u};
    const aurora::ViewportId otherVp{8u, 1u};

    VegetationRenderSource source({aurora::BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
    auto                   shaderFs = MakeVirtualVegetationShaderFiles();

    aurora::SceneExtensionSourceView    view{worldId, vp0, Vector3{16.f, 4.f, 16.f}};
    aurora::SceneExtensionSourceContext ctx{};
    ctx.scene           = {0u, 1u};
    ctx.hostEpoch       = 1u;
    ctx.renderer        = aurora::RendererInfo{.backend = aurora::API::VULKAN};
    ctx.views           = std::span(&view, 1u);
    ctx.shaders.sources = shaderFs;

    // Frame 1: load 2 cells (3 instances each = 6 total) -> emits initial delta payload.
    source.OnCellLoaded(worldId, MakeVegetationCell(0, 0, 3u));
    source.OnCellLoaded(worldId, MakeVegetationCell(1, 0, 3u));

    aurora::FramePacket pkt1;
    pkt1.sequence    = 1u;
    pkt1.timeSeconds = 1.0;
    ASSERT_FALSE(source.Append(pkt1, ctx).has_value());
    ASSERT_EQ(pkt1.featureCommands.size(), 1u);
    ASSERT_EQ(pkt1.extensions.size(), 1u);
    EXPECT_TRUE(pkt1.extensions[0].bytes.empty());
    ASSERT_NE(pkt1.extensions[0].snapshot, nullptr);

    auto feature = source.GetFeature();
    ASSERT_NE(feature, nullptr);
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));

    MockVegetationPrepareContext prepCtx;
    aurora::PreparedViewData     pvd{};
    pvd.id                  = {0u, 1u};
    pvd.view.scene          = {0u, 1u};
    pvd.view.output         = vp0;
    pvd.view.cameraPosition = Vector3{16.f, 4.f, -10.f};
    pvd.view.view           = MakeVegLookAt(pvd.view.cameraPosition, Vector3{16.f, 1.f, 16.f}, Vector3{0.f, 1.f, 0.f});
    pvd.view.projection     = MakeVegPerspective(60.f, 16.f / 9.f, 0.5f, 300.f);
    prepCtx.frame->views.push_back(pvd);
    prepCtx.frame->packetSequence = 1u;
    prepCtx.frame->timeSeconds    = 1.0;
    prepCtx.frame->extensions     = pkt1.extensions;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));

    MockVegetationBuildContext buildCtx(prepCtx.inputs);
    {
        aurora::SceneStageSlotTable   slotTable;
        aurora::SceneStageViewContext viewStage{prepCtx.frame->views.front()};
        viewStage.color                  = aurora::GraphImageHandle{1u, 100u};
        viewStage.depth                  = aurora::GraphImageHandle{1u, 101u};
        viewStage.extent                 = aurora::Extent2D{64u, 64u};
        viewStage.jitteredViewProjection = pvd.view.projection * pvd.view.view;
        viewStage.slots                  = &slotTable;
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
            feature->OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, buildCtx, viewStage, pkt1.extensions[0])));
    }
    feature->OnFrameCommitted(1u);
    EXPECT_EQ(buildCtx.livePersistentBuffers->size(), 4u);
    EXPECT_EQ(feature->GetStats().residentCells, 2u);
    EXPECT_EQ(feature->GetStats().residentInstances, 6u);
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(otherVp));

    // Frames 2..3: steady-state idle even as timeSeconds advances -> emits ZERO extensions (omits idle heartbeat).
    for (uint64_t seq = 2u; seq <= 3u; ++seq) {
        aurora::FramePacket steady;
        steady.sequence    = seq;
        steady.timeSeconds = static_cast<double>(seq) * 1.5;
        ASSERT_FALSE(source.Append(steady, ctx).has_value());
        EXPECT_TRUE(steady.featureCommands.empty());
        EXPECT_TRUE(steady.extensions.empty()) << "unexpected heartbeat at seq=" << seq;
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));
    }

    // Frame 4: config/wind mutation emits delta, then Frame 5 steady-state returns to 0 extensions.
    {
        VegetationWindConfig   wind{};
        VegetationRenderConfig cfg{};
        wind.strength = 0.9f;
        source.OnRenderConfigChanged(worldId, wind, cfg);

        aurora::FramePacket cfgPkt;
        cfgPkt.sequence = 4u;
        ASSERT_FALSE(source.Append(cfgPkt, ctx).has_value());
        ASSERT_EQ(cfgPkt.extensions.size(), 1u);
        EXPECT_TRUE(cfgPkt.extensions[0].bytes.empty());
        prepCtx.frame->packetSequence = 4u;
        prepCtx.frame->extensions     = cfgPkt.extensions;
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
        feature->OnFrameCommitted(4u);

        aurora::FramePacket idleAfterCfg;
        idleAfterCfg.sequence = 5u;
        ASSERT_FALSE(source.Append(idleAfterCfg, ctx).has_value());
        EXPECT_TRUE(idleAfterCfg.extensions.empty());
    }

    // Frame 6: partial unload (cell 0,0) -> emits removal delta; residentCells drops to 1.
    source.OnCellUnloaded(worldId, 0, 0);
    aurora::FramePacket pkt6;
    pkt6.sequence = 6u;
    ASSERT_FALSE(source.Append(pkt6, ctx).has_value());
    ASSERT_EQ(pkt6.extensions.size(), 1u);
    EXPECT_TRUE(pkt6.extensions[0].bytes.empty());
    {
        const auto dec = DecodeVegetationRenderPayload(pkt6.extensions[0]);
        ASSERT_TRUE(std::holds_alternative<const VegetationRenderSnapshot *>(dec));
        const auto *snap = std::get<const VegetationRenderSnapshot *>(dec);
        ASSERT_EQ(snap->removed.size(), 1u);
        EXPECT_EQ(snap->removed[0], (std::pair<int32_t, int32_t>{0, 0}));
        EXPECT_TRUE(snap->addedOrUpdated.empty());
    }
    prepCtx.frame->packetSequence = 6u;
    prepCtx.frame->extensions     = pkt6.extensions;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(6u);
    EXPECT_EQ(feature->GetStats().residentCells, 1u);
    EXPECT_EQ(feature->GetStats().residentInstances, 3u);
    EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp0));

    // Frame 7: FINAL-CELL UNLOAD (resident.empty() && !pendingRemoved.empty()) -> MUST emit final removal delta.
    source.OnCellUnloaded(worldId, 1, 0);
    aurora::FramePacket pkt7;
    pkt7.sequence = 7u;
    ASSERT_FALSE(source.Append(pkt7, ctx).has_value());
    ASSERT_EQ(pkt7.extensions.size(), 1u);
    EXPECT_TRUE(pkt7.extensions[0].bytes.empty());
    {
        const auto dec = DecodeVegetationRenderPayload(pkt7.extensions[0]);
        ASSERT_TRUE(std::holds_alternative<const VegetationRenderSnapshot *>(dec));
        const auto *snap = std::get<const VegetationRenderSnapshot *>(dec);
        ASSERT_EQ(snap->removed.size(), 1u);
        EXPECT_EQ(snap->removed[0], (std::pair<int32_t, int32_t>{1, 0}));
        EXPECT_TRUE(snap->addedOrUpdated.empty());
    }

    prepCtx.frame->packetSequence = 7u;
    prepCtx.frame->extensions     = pkt7.extensions;
    const size_t buffersBeforeFinalUnload = buildCtx.livePersistentBuffers->size();
    ASSERT_EQ(buffersBeforeFinalUnload, 4u);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature->OnPrepare(prepCtx)));
    feature->OnFrameCommitted(7u);
    EXPECT_EQ(feature->GetStats().residentCells, 0u);
    EXPECT_EQ(feature->GetStats().residentInstances, 0u);
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_LT(buildCtx.livePersistentBuffers->size(), buffersBeforeFinalUnload);
    EXPECT_EQ(buildCtx.livePersistentBuffers->size(), 0u);

    // Frames 8..9: subsequent idle frames after all cells unloaded emit ZERO extensions.
    for (uint64_t seq = 8u; seq <= 9u; ++seq) {
        aurora::FramePacket idle;
        idle.sequence    = seq;
        idle.timeSeconds = static_cast<double>(seq);
        ASSERT_FALSE(source.Append(idle, ctx).has_value());
        EXPECT_TRUE(idle.extensions.empty()) << "spurious extension at seq=" << seq;
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    }

    feature->OnRetired();
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_EQ(feature->GetStats().residentCells, 0u);
}

TEST(Stage4VegetationZeroCopyAndLeakTest, SecondViewportBindsCleanlyAndRetireCleansUpState)
{
    ScopedVegetationCompiler compilerScope;

    const Uuid               worldId = Uuid::Create();
    const aurora::ViewportId vp0{0u, 1u};
    const aurora::ViewportId vp1{1u, 1u};

    VegetationRenderSource source({aurora::BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 2u});
    auto                   shaderFs = MakeVirtualVegetationShaderFiles();
    source.OnCellLoaded(worldId, MakeVegetationCell(0, 0, 2u));

    std::vector<aurora::SceneExtensionSourceView> views{{worldId, vp0, Vector3{0.f, 4.f, 0.f}}};
    aurora::SceneExtensionSourceContext           ctx{};
    ctx.scene           = {0u, 1u};
    ctx.hostEpoch       = 1u;
    ctx.renderer        = aurora::RendererInfo{.backend = aurora::API::VULKAN};
    ctx.views           = views;
    ctx.shaders.sources = shaderFs;

    MockVegetationPrepareContext prepCtx;
    aurora::FramePacket          pkt1;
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

    views.push_back({worldId, vp1, Vector3{10.f, 4.f, 10.f}});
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

    aurora::FramePacket pkt3;
    pkt3.sequence = 3u;
    ASSERT_FALSE(source.Append(pkt3, ctx).has_value());
    EXPECT_TRUE(pkt3.extensions.empty());

    feature->OnRetired();
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp0));
    EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp1));
    EXPECT_EQ(feature->GetStats().residentCells, 0u);
}
