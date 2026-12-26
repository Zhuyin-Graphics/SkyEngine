#include "RenderThreadSystem.h"
#include "graph/FrameGraphBuilder.h"
#include "resource/PagedSlotMap.h"
#include "resource/RenderResourceManager.h"
#include "resource/UnifiedGeometryPool.h"

#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <common/MockRenderBackend.h>
#include <core/hash/Fnv1a.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    DecodedTextureData MakeTestTexture(uint32_t width, uint32_t height, uint8_t value, uint32_t mipLevels = 1, bool bindless = false)
    {
        DecodedTextureData data;
        data.desc.imageType   = ImageType::IMAGE_2D;
        data.desc.format      = PixelFormat::RGBA8_UNORM;
        data.desc.extent      = {width, height, 1u};
        data.desc.mipLevels   = mipLevels;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        data.desc.memory      = MemoryType::GPU_ONLY;
        data.registerBindless = bindless;
        uint32_t w            = width;
        uint32_t h            = height;
        for (uint32_t mip = 0; mip < mipLevels; ++mip) {
            DecodedImageMip level;
            level.mipLevel = mip;
            level.extent   = {w, h, 1u};
            level.rowPitch = w * 4u;
            level.bytes.assign(size_t(w) * size_t(h) * 4u, static_cast<uint8_t>(value + mip));
            data.mips.push_back(std::move(level));
            w = std::max(1u, w / 2u);
            h = std::max(1u, h / 2u);
        }
        return data;
    }

    MeshGeometryData MakeTestMeshGeometry(uint32_t vertexBytes, uint32_t indexBytes, uint8_t fill)
    {
        MeshGeometryData geom;
        geom.vertexStride = 16u;
        geom.vertexCount  = vertexBytes / 16u;
        geom.attributes.push_back(RasterVertexAttribute{0u, 0u, 0u, Format::F_RGB32, "POSITION", 0u});
        geom.semanticMask.Set(VertexSemantic::POSITION);
        geom.bounds = {Vector3(-1.f), Vector3(1.f)};
        geom.vertexBytes.assign(vertexBytes, fill);
        geom.indexType = IndexType::U32;
        geom.indexBytes.assign(indexBytes, fill);
        MeshLodDesc lod;
        lod.indexType  = IndexType::U32;
        lod.indexCount = indexBytes / 4u;
        lod.subMeshes.push_back(MeshSubMeshRange{.firstIndex = 0u, .indexCount = lod.indexCount, .vertexOffset = 0, .materialSlot = 0u});
        geom.lods.push_back(std::move(lod));
        return geom;
    }

    ShaderStageArtifactPtr MakeSealedStage(ShaderStageFlagBit stage, const std::string &entry, const std::string &tag, ShaderReflection reflection)
    {
        static constexpr std::array<uint8_t, 20> kDummySpirv = {
            0x03u, 0x02u, 0x23u, 0x07u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
            0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        ShaderStageArtifact artifact;
        artifact.data.assign(kDummySpirv.begin(), kDummySpirv.end());
        artifact.identity.sourcePath  = "test/rrm-material.slang";
        artifact.identity.sourceEntry = entry;
        artifact.identity.nativeEntry = entry;
        artifact.identity.stage       = stage;
        artifact.identity.sourceHash  = Fnv1a64("test/rrm-material.slang");
        artifact.identity.variantHash = Fnv1a64(tag.c_str());
        artifact.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
        artifact.identity.producer    = {"rrm-test", "1", 1u, ShaderReflection::kProtocolVersion, 0u};

        reflection.kind         = ShaderReflectionKind::STAGE;
        reflection.stages       = stage;
        reflection.complete     = true;
        reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
        reflection.nativeBindings.clear();
        for (const auto &res : reflection.resources) {
            reflection.nativeBindings.push_back({res.set, res.binding, stage, res.binding, ShaderNativeCategory::DESCRIPTOR, res.set, res.count});
        }
        artifact.reflection = std::move(reflection);

        std::string err;
        EXPECT_TRUE(SealShaderArtifact(artifact, err)) << err;
        return std::make_shared<const ShaderStageArtifact>(std::move(artifact));
    }

    RenderTechniqueData MakeTestTechniqueProgram(IRenderBackend &backend, const std::string &tag, bool withAlbedoTex = true)
    {
        ShaderReflection vsRefl;
        vsRefl.vertexInputs = {{"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u}};

        ShaderReflection fsRefl;
        ShaderBlockLayout block;
        block.name       = "gMat";
        block.structName = "MatParams";
        block.set        = 2u;
        block.binding    = 0u;
        block.size       = 32u;
        block.alignment  = 16u;
        block.members    = {
            ShaderBlockMember{
                .name = "roughness", .offset = 0u, .size = 4u, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::SCALAR, .alignment = 4u, .scalarBytes = 4u},
        };
        ShaderResource ubo{"gMat", ShaderResourceType::UNIFORM_BUFFER, 2u, 0u, 1u};
        ubo.stages           = ShaderStageFlagBit::FS;
        ubo.declarationOwner = "test/rrm-material";
        fsRefl.resources.push_back(ubo);
        fsRefl.declarations.push_back(ubo);
        fsRefl.blocks.push_back(block);
        fsRefl.declaredBlocks.push_back(block);
        if (withAlbedoTex) {
            ShaderResource tex{"albedo", ShaderResourceType::SAMPLED_IMAGE, 2u, 1u, 1u};
            tex.texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4u, false, false};
            tex.stages           = ShaderStageFlagBit::FS;
            tex.declarationOwner = "test/rrm-material";
            fsRefl.resources.push_back(tex);
            fsRefl.declarations.push_back(tex);
        }

        RenderTechniqueData prog;
        prog.backend  = backend.GetAPI();
        prog.vertex   = MakeSealedStage(ShaderStageFlagBit::VS, "VSMain", tag + "_vs", std::move(vsRefl));
        prog.fragment = MakeSealedStage(ShaderStageFlagBit::FS, "FSMain", tag + "_fs", std::move(fsRefl));
        std::string err;
        EXPECT_TRUE(MergeShaderReflections(prog.vertex->reflection, prog.reflection, err)) << err;
        EXPECT_TRUE(MergeShaderReflections(prog.fragment->reflection, prog.reflection, err)) << err;
        return prog;
    }

    std::shared_ptr<const RenderMaterialData> MakeTestMaterialData(IRenderBackend &backend, const std::string &tag, bool withSkinnedVariant = false)
    {
        auto data = std::make_shared<RenderMaterialData>();
        RenderMaterialTechnique tech;
        tech.tag = Name("opaque");
        if (withSkinnedVariant) {
            tech.variants.push_back(RenderTechniqueVariantData{
                .program = MakeTestTechniqueProgram(backend, tag + "_rigid"), .pipeline = {}, .skinned = false, .vertexMask = 0x7u});
            tech.variants.push_back(RenderTechniqueVariantData{
                .program = MakeTestTechniqueProgram(backend, tag + "_skinned"), .pipeline = {}, .skinned = true, .vertexMask = 0x7u});
        } else {
            tech.program = MakeTestTechniqueProgram(backend, tag);
        }
        data->techniques.push_back(std::move(tech));
        return data;
    }

    void CompletePendingUploads(MockRenderBackend &backend)
    {
        const auto records = backend.GetUploadRecords();
        if (!records.empty()) {
            backend.CompleteUploadUpTo(records.back().timelineValue);
        }
    }

    std::unique_ptr<IFrameContext> CreateReadyContext(MockRenderBackend &backend)
    {
        auto ctxVar = backend.CreateFrameContext();
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxVar));
        if (!std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxVar)) {
            return {};
        }
        return std::move(std::get<std::unique_ptr<IFrameContext>>(ctxVar));
    }

    SyncPoint SubmitPendingFrame(IFrameContext &ctx)
    {
        auto slotVar = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotVar));
        if (!std::holds_alternative<BackendFrameSlot>(slotVar)) {
            return {};
        }
        const auto slot = std::get<BackendFrameSlot>(slotVar);

        FrameGraphBuilder builder;
        Image::Descriptor imgDesc{};
        imgDesc.format = PixelFormat::RGBA8_UNORM;
        imgDesc.extent = {4u, 4u, 1u};
        imgDesc.usage  = ImageUsageFlagBit::RENDER_TARGET;
        auto imgVar    = builder.CreateTransient(imgDesc);
        EXPECT_TRUE(std::holds_alternative<GraphImageHandle>(imgVar));
        if (!std::holds_alternative<GraphImageHandle>(imgVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        const auto img = std::get<GraphImageHandle>(imgVar);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.ClearImage(ClearImagePass{.image = img, .sideEffect = true})));
        auto frozenVar = builder.Freeze();
        EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozenVar));
        if (!std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozenVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto compiledVar = ctx.Compile(slot, std::get<std::shared_ptr<const FrozenFrameGraph>>(frozenVar));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledVar));
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto compiled    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiledVar));
        auto dispatchVar = ctx.Dispatch(compiled, nullptr);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatchVar));
        if (!std::holds_alternative<EncodingTicket>(dispatchVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto collectVar = ctx.TryCollect(std::get<EncodingTicket>(dispatchVar));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectVar));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collectVar)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto recorded  = std::move(std::get<std::unique_ptr<RecordedFrame>>(collectVar));
        auto submitVar = ctx.Submit(recorded);
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(submitVar));
        if (!std::holds_alternative<SubmissionAccepted>(submitVar)) {
            return {};
        }
        return SyncPoint{ctx.GetTimelineId(), std::get<SubmissionAccepted>(submitVar).token.serial};
    }

    void CompleteFramePoint(MockRenderBackend &backend, IFrameContext &ctx, SyncPoint point)
    {
        backend.CompleteTimeline(point.timeline, point.value);
        std::array<FrameCompletion, 4> done{};
        (void)ctx.PollCompleted(done);
    }

    void DrainAllUploads(RenderResourceHost &host, RenderResourceManager &mgr, MockRenderBackend &backend)
    {
        const auto ops = host.DrainPendingOps();
        if (!ops.empty()) {
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
        }
        for (int iter = 0; iter < 32; ++iter) {
            CompletePendingUploads(backend);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
            if (mgr.PendingUploadCount() == 0 && !mgr.HasInflightUploads()) {
                break;
            }
        }
    }
} // namespace

TEST(RenderResourceManagerTest, PagedSlotMapKeepsAddressesStableAcrossMultiPageGrowth)
{
    PagedSlotMap<TextureResTag, uint64_t, 64> map;
    ResourceHandleAllocator<TextureResTag>    alloc;

    const auto firstHandle = alloc.Allocate();
    uint64_t  *firstPtr    = map.InsertAt(firstHandle, 0x12345678ull);
    ASSERT_NE(firstPtr, nullptr);

    std::vector<TextureResHandle> handles;
    handles.push_back(firstHandle);
    for (uint32_t i = 1; i < 300u; ++i) {
        const auto h = alloc.Allocate();
        ASSERT_TRUE(h.IsValid());
        ASSERT_NE(map.InsertAt(h, uint64_t(i) * 17ull), nullptr);
        handles.push_back(h);
    }
    EXPECT_GE(map.PageCount(), 5u);
    EXPECT_EQ(map.Find(firstHandle), firstPtr);
    EXPECT_EQ(*firstPtr, 0x12345678ull);

    // Recycling increments generation so stale handles are rejected.
    ASSERT_TRUE(map.Erase(firstHandle));
    ASSERT_TRUE(alloc.Recycle(firstHandle));
    EXPECT_EQ(map.Find(firstHandle), nullptr);

    const auto reused = alloc.Allocate();
    EXPECT_EQ(reused.index, firstHandle.index);
    EXPECT_EQ(reused.generation, firstHandle.generation + 1u);
    ASSERT_NE(map.InsertAt(reused, 999ull), nullptr);
    EXPECT_EQ(map.Find(firstHandle), nullptr);
    EXPECT_EQ(*map.Find(reused), 999ull);
}

TEST(RenderResourceManagerTest, BuiltinFallbacksExistAndSubstituteOnUnloadedQueuedAndFailed)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);

    RenderResourceBudgetConfig budget;
    budget.maxUploadBytesPerFrame = 64u;
    budget.maxInflightUploadBytes = 64u;
    auto mgrVar                   = RenderResourceManager::Create(backend, threads, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    const auto white      = mgr.GetFallbackTexture(FallbackTextureKind::WHITE);
    const auto black      = mgr.GetFallbackTexture(FallbackTextureKind::BLACK);
    const auto flatNormal = mgr.GetFallbackTexture(FallbackTextureKind::FLAT_NORMAL);
    const auto errorCheck = mgr.GetFallbackTexture(FallbackTextureKind::ERROR_CHECKER);
    EXPECT_TRUE(white.IsValid());
    EXPECT_TRUE(black.IsValid());
    EXPECT_TRUE(flatNormal.IsValid());
    EXPECT_TRUE(errorCheck.IsValid());
    EXPECT_NE(white, black);

    CompletePendingUploads(backend);
    const auto whiteBytes = backend.ReadMockImage(white);
    ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(whiteBytes));
    EXPECT_EQ(std::get<std::vector<uint8_t>>(whiteBytes), (std::vector<uint8_t>{255u, 255u, 255u, 255u}));
    const auto normalBytes = backend.ReadMockImage(flatNormal);
    ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(normalBytes));
    EXPECT_EQ(std::get<std::vector<uint8_t>>(normalBytes), (std::vector<uint8_t>{128u, 128u, 255u, 255u}));

    // Unregistered handle falls back cleanly without failing frames.
    RenderResourceHandlePool pool;
    const auto               missing = pool.AllocateTexture();
    EXPECT_EQ(mgr.ResolveTextureImage(missing, FallbackTextureKind::FLAT_NORMAL), flatNormal);

    // Hold uploads pending so first 4x4 (64B) saturates budget and second stays queued (UPLOADING -> fallback).
    backend.SetAutoCompleteUploads(false);
    RenderTexture firstTex  = host->CreateTexture(MakeTestTexture(4u, 4u, 0x33u, 1u, true), Uuid::CreateWithSeed(1), 1u);
    RenderTexture queuedTex = host->CreateTexture(MakeTestTexture(4u, 4u, 0x44u, 1u, false), Uuid::CreateWithSeed(2), 1u);
    ASSERT_TRUE(firstTex.IsValid() && queuedTex.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));

    const auto *queuedSlot = mgr.FindTextureReadOnly(queuedTex.GetHandle());
    ASSERT_NE(queuedSlot, nullptr);
    EXPECT_EQ(queuedSlot->state, ResidencyState::UPLOADING);
    EXPECT_EQ(mgr.ResolveTextureImage(queuedTex.GetHandle(), FallbackTextureKind::WHITE), white);

    // Failing firstTex upload rolls it back from published RESIDENT to FAILED and substitutes fallback.
    const auto records = backend.GetUploadRecords();
    ASSERT_FALSE(records.empty());
    backend.FailUpload(records.back().timelineValue);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    const auto *firstSlot = mgr.FindTextureReadOnly(firstTex.GetHandle());
    ASSERT_NE(firstSlot, nullptr);
    EXPECT_EQ(firstSlot->state, ResidencyState::FAILED);
    EXPECT_FALSE(firstSlot->gpuImage.IsValid());
    EXPECT_EQ(mgr.ResolveTextureImage(firstTex.GetHandle(), FallbackTextureKind::ERROR_CHECKER), errorCheck);

    queuedTex = RenderTexture{};
    firstTex  = RenderTexture{};
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, MultiThreadedHostCreationPrepareReadsAndZeroLeakShutdown)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 4});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);

    auto mgrVar = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    // Register 1 shared MaterialTemplate with rigid and skinned variants.
    RenderMaterial mat = host->CreateMaterialWithData(MakeTestMaterialData(backend, "mt", true), Uuid::CreateWithSeed(900), 1u, 1u);
    ASSERT_TRUE(mat.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const auto *tplSlot = mgr.FindMaterialTemplateReadOnly(mat.GetHandle());
    ASSERT_NE(tplSlot, nullptr);
    ASSERT_EQ(tplSlot->variants.size(), 2u);
    const ShaderHandle opaquePso  = tplSlot->variants[0].shader;
    const ShaderHandle skinnedPso = tplSlot->variants[1].shader;
    ASSERT_TRUE(opaquePso.IsValid() && skinnedPso.IsValid());

    std::mutex                          collectMutex;
    std::vector<RenderTexture>          texProxies;
    std::vector<RenderMesh>             meshProxies;
    std::vector<RenderMaterialInstance> instProxies;

    // 4 concurrent Host threads create textures, meshes, and material instances simultaneously.
    std::vector<std::thread> producerThreads;
    for (uint32_t t = 0; t < 4u; ++t) {
        producerThreads.emplace_back([&, t]() {
            std::vector<RenderTexture>          localTex;
            std::vector<RenderMesh>             localMesh;
            std::vector<RenderMaterialInstance> localInst;
            for (uint32_t i = 0; i < 32u; ++i) {
                const uint32_t idx = t * 32u + i;
                localTex.push_back(host->CreateTexture(MakeTestTexture(8u, 8u, static_cast<uint8_t>(idx & 0xFFu), 1u, (idx % 4u) == 0u),
                                                       Uuid::CreateWithSeed(100u + idx), 1u));
            }
            for (uint32_t i = 0; i < 16u; ++i) {
                const uint32_t idx = t * 16u + i;
                localMesh.push_back(
                    host->CreateMesh(MakeTestMeshGeometry(256u, 128u, static_cast<uint8_t>(idx & 0xFFu)), Uuid::CreateWithSeed(500u + idx), 1u));
                auto inst = mat.CreateInstance(Uuid::CreateWithSeed(700u + idx), 1u);
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.25f + 0.01f * float(idx))));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetTexture(Name("albedo"), localTex[i * 2u])));
                localInst.push_back(std::move(inst));
            }
            std::lock_guard lock(collectMutex);
            texProxies.insert(texProxies.end(), localTex.begin(), localTex.end());
            meshProxies.insert(meshProxies.end(), localMesh.begin(), localMesh.end());
            instProxies.insert(instProxies.end(), localInst.begin(), localInst.end());
        });
    }
    for (auto &th : producerThreads) {
        th.join();
    }
    ASSERT_EQ(texProxies.size(), 128u);
    ASSERT_EQ(meshProxies.size(), 64u);
    ASSERT_EQ(instProxies.size(), 64u);

    DrainAllUploads(*host, mgr, backend);

    const auto telemetry = mgr.GetTelemetry();
    EXPECT_EQ(telemetry.residentTextures, 128u);
    EXPECT_EQ(telemetry.residentMeshes, 64u);
    EXPECT_EQ(telemetry.residentTemplates, 1u);
    EXPECT_EQ(telemetry.residentInstances, 65u);
    EXPECT_EQ(telemetry.cpuDecodeBytes, 0u);
    EXPECT_EQ(telemetry.inflightUploadBytes, 0u);

    // Concurrent lock-free reads across RenderFramePool during active PrepareReadScope; mutations rejected.
    mgr.BeginPrepareReadScope();
    const auto illegalMutation = mgr.BeginFrameBoundary();
    ASSERT_TRUE(std::holds_alternative<FrameError>(illegalMutation));
    EXPECT_EQ(std::get<FrameError>(illegalMutation).code, FrameErrorCode::INVALID_STATE);

    std::atomic<uint32_t> verifiedReads{0};
    auto                  future = threads.FramePool().Parallel(4u, [&](uint32_t workerIdx, uint32_t, ThreadContext &) {
        for (size_t i = workerIdx; i < instProxies.size(); i += 4u) {
            const MaterialInstanceResHandle instHandle = instProxies[i].GetHandle();
            const auto                     *inst       = mgr.FindMaterialInstanceReadOnly(instHandle);
            if (inst && inst->state == ResidencyState::RESIDENT && inst->params.contentHash != 0 &&
                mgr.ResolveMaterialShader(instHandle, Name("opaque"), 0x7u, false) == opaquePso &&
                mgr.ResolveMaterialShader(instHandle, Name("opaque"), 0x7u, true) == skinnedPso && !inst->params.textures.empty() &&
                mgr.ResolveTextureImage(inst->params.textures[0].texture) != mgr.GetFallbackTexture(FallbackTextureKind::WHITE)) {
                verifiedReads.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    });
    future.wait();
    mgr.EndPrepareReadScope();
    EXPECT_EQ(verifiedReads.load(std::memory_order_relaxed), 64u);

    instProxies.clear();
    meshProxies.clear();
    texProxies.clear();
    mat = RenderMaterial{};
    host->Close();
    mgr.Shutdown();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, MultiMipTextureUploadsWholeChainInSingleBatchAndFailureRollsBack)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);

    // 16x16 mip0 = 1024B, 8x8 mip1 = 256B, 4x4 mip2 = 64B (1344B total).
    // Even with maxUploadBytesPerFrame = 300B, whole-texture upload submits all 3 mips together (no PARTIAL_RESIDENT slicing).
    RenderResourceBudgetConfig budget;
    budget.maxUploadBytesPerFrame = 300u;
    budget.maxInflightUploadBytes = 4096u;
    auto mgrVar                   = RenderResourceManager::Create(backend, threads, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    CompletePendingUploads(backend);
    backend.SetAutoCompleteUploads(false);
    const size_t recordsBefore = backend.GetUploadRecords().size();

    RenderTexture tex = host->CreateTexture(MakeTestTexture(16u, 16u, 0x20u, 3u, false), Uuid::CreateWithSeed(42), 1u);
    ASSERT_TRUE(tex.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));

    const auto recordsAfter = backend.GetUploadRecords();
    ASSERT_EQ(recordsAfter.size(), recordsBefore + 1u);
    EXPECT_EQ(recordsAfter.back().imageCount, 3u);
    EXPECT_EQ(recordsAfter.back().copyBytes, 1024u + 256u + 64u);
    EXPECT_EQ(mgr.PendingUploadCount(), 0u);

    const auto *slot = mgr.FindTextureReadOnly(tex.GetHandle());
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
    EXPECT_EQ(slot->desc.mipLevels, 3u);
    EXPECT_TRUE(slot->pendingUploadSync.IsValid());

    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
    EXPECT_EQ(slot->desc.mipLevels, 3u);
    EXPECT_EQ(mgr.ResolveTextureImage(tex.GetHandle()), slot->gpuImage);

    // Whole-texture upload failure on a bindless texture rolls back cleanly and destroys its image + bindless slot.
    RenderTexture badTex = host->CreateTexture(MakeTestTexture(8u, 8u, 0x77u, 2u, true), Uuid::CreateWithSeed(43), 1u);
    ASSERT_TRUE(badTex.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const auto failRecs = backend.GetUploadRecords();
    ASSERT_FALSE(failRecs.empty());
    backend.FailUpload(failRecs.back().timelineValue);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    const auto *badSlot = mgr.FindTextureReadOnly(badTex.GetHandle());
    ASSERT_NE(badSlot, nullptr);
    EXPECT_EQ(badSlot->state, ResidencyState::FAILED);
    EXPECT_FALSE(badSlot->gpuImage.IsValid());
    EXPECT_FALSE(badSlot->bindless.IsValid());

    badTex = RenderTexture{};
    tex    = RenderTexture{};
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().bindless, 0u);
}

TEST(RenderResourceManagerTest, AtomicHotReloadRetiresOldBySerialAndPreservesPriorOnFailure)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);

    auto mgrVar = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    RenderTexture tex     = host->CreateTexture(MakeTestTexture(4u, 4u, 0x11u, 1u, true), Uuid::CreateWithSeed(10), 1u);
    RenderTexture sibling = host->CreateTexture(MakeTestTexture(4u, 4u, 0x22u, 1u, false), Uuid::CreateWithSeed(11), 1u);
    ASSERT_TRUE(tex.IsValid() && sibling.IsValid());

    auto frameCtx = CreateReadyContext(backend);
    ASSERT_TRUE(frameCtx);

    DrainAllUploads(*host, mgr, backend);

    const auto *slot        = mgr.FindTextureReadOnly(tex.GetHandle());
    const auto *siblingSlot = mgr.FindTextureReadOnly(sibling.GetHandle());
    ASSERT_NE(slot, nullptr);
    ASSERT_NE(siblingSlot, nullptr);
    const ImageHandle oldImage          = slot->gpuImage;
    const uint64_t    oldBindingVersion = slot->bindingVersion;
    const ImageHandle siblingImage      = siblingSlot->gpuImage;
    const uint64_t    siblingVersion    = siblingSlot->bindingVersion;

    // Failed hot-reload upload rev 2 must preserve oldImage, bindingVersion, and RESIDENT state.
    backend.SetAutoCompleteUploads(false);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadTexture(tex, MakeTestTexture(4u, 4u, 0x55u, 1u, true), 2u)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    {
        const auto recs = backend.GetUploadRecords();
        ASSERT_FALSE(recs.empty());
        backend.FailUpload(recs.back().timelineValue);
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
    EXPECT_EQ(slot->gpuImage, oldImage);
    EXPECT_EQ(slot->bindingVersion, oldBindingVersion);

    // Pin oldImage on an in-flight frame sync point, then perform successful atomic hot-reload rev 3.
    const SyncPoint pinPoint = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(pinPoint.IsValid());
    mgr.RecordTextureUse(tex.GetHandle(), pinPoint);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadTexture(tex, MakeTestTexture(4u, 4u, 0x99u, 1u, true), 3u)));
    // Submit hot-reload upload; while GPU transfer is still in-flight, oldImage remains active.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    EXPECT_EQ(slot->gpuImage, oldImage);

    // Completing upload timeline atomically swaps to the new image while keeping oldImage pinned in retirement.
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

    EXPECT_NE(slot->gpuImage, oldImage);
    EXPECT_EQ(slot->revision, 3u);
    EXPECT_EQ(slot->bindingVersion, oldBindingVersion + 1u);
    EXPECT_EQ(mgr.GetTelemetry().hotReloadCount, 1u);
    // Sibling untouched.
    EXPECT_EQ(siblingSlot->gpuImage, siblingImage);
    EXPECT_EQ(siblingSlot->bindingVersion, siblingVersion);
    // Old image still alive in retirement before pinPoint completes.
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_TRUE(std::holds_alternative<std::vector<uint8_t>>(backend.ReadMockImage(oldImage)));

    // Completing pinPoint deterministically retires oldImage and its bindless slot.
    CompleteFramePoint(backend, *frameCtx, pinPoint);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReadMockImage(oldImage)));

    // MaterialTemplate hot-reload updates shared shader without rebuilding MaterialInstances.
    RenderMaterial         mat  = host->CreateMaterialWithData(MakeTestMaterialData(backend, "hr_v1"), Uuid::CreateWithSeed(50), 1u, 1u);
    RenderMaterialInstance inst = mat.CreateInstance(Uuid::CreateWithSeed(51), 1u);
    ASSERT_TRUE(mat.IsValid() && inst.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const ShaderHandle sh1 = mgr.ResolveMaterialShader(inst.GetHandle(), Name("opaque"));
    ASSERT_TRUE(sh1.IsValid());
    ASSERT_EQ(backend.GetLiveResourceCounts().shaders, 1u);

    const SyncPoint tplPin = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(tplPin.IsValid());
    mgr.RecordMaterialTemplateUse(mat.GetHandle(), tplPin);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadMaterial(mat, MakeTestMaterialData(backend, "hr_v2"), 2u)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const ShaderHandle sh2 = mgr.ResolveMaterialShader(inst.GetHandle(), Name("opaque"));
    ASSERT_TRUE(sh2.IsValid());
    EXPECT_NE(sh2, sh1);
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, 2u);
    CompleteFramePoint(backend, *frameCtx, tplPin);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, 1u);

    inst    = RenderMaterialInstance{};
    mat     = RenderMaterial{};
    sibling = RenderTexture{};
    tex     = RenderTexture{};
    frameCtx.reset();
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, UnifiedGeometryPoolSubAllocationCoalescingOverflowAndSerialRetirement)
{
    MockRenderBackend backend;
    auto              frameCtx = CreateReadyContext(backend);
    ASSERT_TRUE(frameCtx);
    UnifiedGeometryPoolConfig cfg;
    cfg.vertexPageBytes = 4096u;
    cfg.indexPageBytes  = 2048u;
    cfg.vertexAlignment = 16u;
    cfg.indexAlignment  = 4u;

    UnifiedGeometryPool pool(backend, cfg);

    uint32_t   created = 0u;
    const auto v0      = std::get<GeometryPoolAllocation>(pool.AllocateVertices(250u, &created));
    EXPECT_EQ(created, 1u);
    const auto v1      = std::get<GeometryPoolAllocation>(pool.AllocateVertices(512u, &created));
    EXPECT_EQ(created, 0u);
    const auto v2      = std::get<GeometryPoolAllocation>(pool.AllocateVertices(256u, &created));
    EXPECT_EQ(created, 0u);
    EXPECT_EQ(pool.VertexPageCount(), 1u);
    EXPECT_TRUE(v0.IsPooled() && v1.IsPooled() && v2.IsPooled());
    EXPECT_EQ(v0.buffer, v1.buffer);
    EXPECT_EQ(v1.buffer, v2.buffer);
    EXPECT_EQ(v0.offset % 16u, 0u);
    EXPECT_EQ(v0.size, 256u);
    EXPECT_EQ(v1.offset, 256u);
    EXPECT_EQ(v2.offset, 768u);

    // Freeing v0 and v2 leaves 2 non-adjacent free blocks; freeing middle v1 coalesces all back to 1 block.
    pool.Free(v0);
    pool.Free(v2);
    EXPECT_EQ(pool.FreeBlockCount(false, 0u), 2u);
    pool.Free(v1);
    EXPECT_EQ(pool.FreeBlockCount(false, 0u), 1u);
    EXPECT_EQ(pool.UsedBytes(), 0u);

    // Oversized mesh exceeds page size and uses a dedicated overflow buffer.
    const auto huge = std::get<GeometryPoolAllocation>(pool.AllocateVertices(6144u, &created));
    EXPECT_FALSE(huge.IsPooled());
    EXPECT_EQ(pool.DedicatedBufferCount(), 1u);

    // Deferred timeline retirement keeps sub-range busy until GPU sync point completes.
    const auto      i0  = std::get<GeometryPoolAllocation>(pool.AllocateIndices(128u));
    const auto      i1  = std::get<GeometryPoolAllocation>(pool.AllocateIndices(128u));
    const SyncPoint sp1 = SubmitPendingFrame(*frameCtx);
    const SyncPoint sp2 = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(sp1.IsValid() && sp2.IsValid());
    EXPECT_EQ(pool.IndexPageCount(), 1u);
    EXPECT_EQ(i0.buffer, i1.buffer);
    RetireSet retireAt2;
    retireAt2.points.push_back(sp2);
    pool.ScheduleFree(i0, retireAt2);
    pool.ScheduleFree(huge, retireAt2);
    backend.CompleteTimeline(sp1.timeline, sp1.value);
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    EXPECT_EQ(pool.DedicatedBufferCount(), 1u);
    backend.CompleteTimeline(sp2.timeline, sp2.value);
    EXPECT_EQ(backend.ReclaimRetired(), 2u);
    EXPECT_EQ(pool.DedicatedBufferCount(), 0u);
    {
        std::array<FrameCompletion, 4> done{};
        (void)frameCtx->PollCompleted(done);
    }

    // Freeing remaining index block lets TrimEmptyPages reclaim both empty pages.
    pool.Free(i1);
    EXPECT_EQ(pool.TrimEmptyPages(), 2u);
    EXPECT_EQ(pool.VertexPageCount(), 0u);
    EXPECT_EQ(pool.IndexPageCount(), 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);

    // Pending retirements during Shutdown must never crash or leak.
    const auto      vPending = std::get<GeometryPoolAllocation>(pool.AllocateVertices(128u));
    const SyncPoint sp3      = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(sp3.IsValid());
    RetireSet retireAt3;
    retireAt3.points.push_back(sp3);
    pool.ScheduleFree(vPending, retireAt3);
    pool.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    backend.CompleteTimeline(sp3.timeline, sp3.value);
    EXPECT_GE(backend.ReclaimRetired(), 1u);
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    {
        std::array<FrameCompletion, 2> done{};
        (void)frameCtx->PollCompleted(done);
    }
    frameCtx.reset();
}

TEST(RenderResourceManagerTest, RenderResourceManagerPoolsStaticMeshesWithHotReloadAndDeferredReuse)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);

    RenderResourceBudgetConfig budget;
    budget.geometryPool.vertexPageBytes = 4096u;
    budget.geometryPool.indexPageBytes  = 2048u;
    budget.geometryPool.vertexAlignment = 16u;
    budget.geometryPool.indexAlignment  = 4u;

    auto mgrVar = RenderResourceManager::Create(backend, threads, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    std::vector<RenderMesh> meshes;
    for (uint32_t i = 0; i < 16u; ++i) {
        meshes.push_back(host->CreateMesh(MakeTestMeshGeometry(192u, 96u, static_cast<uint8_t>(0x30u + i)), Uuid::CreateWithSeed(1000u + i), 1u));
        ASSERT_TRUE(meshes.back().IsValid());
    }
    // Oversized mesh (> 4096B vertex page) verifies dedicated overflow fallback.
    RenderMesh bigMesh = host->CreateMesh(MakeTestMeshGeometry(6144u, 256u, 0xAAu), Uuid::CreateWithSeed(2000u), 1u);
    ASSERT_TRUE(bigMesh.IsValid());

    auto frameCtx = CreateReadyContext(backend);
    ASSERT_TRUE(frameCtx);

    DrainAllUploads(*host, mgr, backend);

    const auto telemetry = mgr.GetTelemetry();
    EXPECT_EQ(telemetry.residentMeshes, 17u);
    EXPECT_EQ(telemetry.geometryVertexPages, 1u);
    EXPECT_EQ(telemetry.geometryIndexPages, 1u);
    EXPECT_EQ(telemetry.geometryDedicatedBuffers, 1u);

    // All 16 small meshes share 1 vertex page and 1 index page with bit-exact uploaded bytes at disjoint offsets.
    const auto *firstSlot = mgr.FindMeshReadOnly(meshes[0].GetHandle());
    ASSERT_NE(firstSlot, nullptr);
    const auto pageVertexBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(firstSlot->vertexBuffer));
    const auto pageIndexBytes  = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(firstSlot->indexBuffer));
    for (uint32_t i = 0; i < 16u; ++i) {
        const auto *slot = mgr.FindMeshReadOnly(meshes[i].GetHandle());
        ASSERT_NE(slot, nullptr);
        EXPECT_EQ(slot->vertexBuffer, firstSlot->vertexBuffer);
        EXPECT_EQ(slot->indexBuffer, firstSlot->indexBuffer);
        EXPECT_EQ(slot->vertexPoolPage, 0u);
        EXPECT_EQ(slot->indexPoolPage, 0u);
        EXPECT_EQ(slot->vertexBufferSize, 192u);
        EXPECT_EQ(slot->indexBufferSize, 96u);
        const uint8_t expectedFill = static_cast<uint8_t>(0x30u + i);
        EXPECT_EQ(pageVertexBytes[slot->vertexBufferOffset], expectedFill);
        EXPECT_EQ(pageVertexBytes[slot->vertexBufferOffset + 191u], expectedFill);
        EXPECT_EQ(pageIndexBytes[slot->indexBufferOffset], expectedFill);
        EXPECT_EQ(pageIndexBytes[slot->indexBufferOffset + 95u], expectedFill);
    }

    const auto *bigSlot = mgr.FindMeshReadOnly(bigMesh.GetHandle());
    ASSERT_NE(bigSlot, nullptr);
    EXPECT_EQ(bigSlot->vertexPoolPage, UINT32_MAX);
    EXPECT_EQ(bigSlot->indexPoolPage, 0u);

    // Hot-reload mesh 0 while pinned: swaps only after upload completes, retires old sub-range after pin completes.
    backend.SetAutoCompleteUploads(false);
    const uint64_t  oldOffset = firstSlot->vertexBufferOffset;
    const SyncPoint pinPoint  = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(pinPoint.IsValid());
    mgr.RecordMeshUse(meshes[0].GetHandle(), pinPoint);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadMesh(meshes[0], MakeTestMeshGeometry(192u, 96u, 0xEEu), 2u)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    EXPECT_EQ(firstSlot->vertexBufferOffset, oldOffset);
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_NE(firstSlot->vertexBufferOffset, oldOffset);
    EXPECT_EQ(backend.ReclaimRetired(), 0u);
    const uint64_t usedWhilePinned = mgr.GetTelemetry().geometryPoolUsedBytes;

    CompleteFramePoint(backend, *frameCtx, pinPoint);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_LT(mgr.GetTelemetry().geometryPoolUsedBytes, usedWhilePinned);
    const auto updatedPageBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(firstSlot->vertexBuffer));
    EXPECT_EQ(updatedPageBytes[firstSlot->vertexBufferOffset], 0xEEu);

    // Releasing all proxy handles frees every pooled and dedicated mesh range cleanly.
    meshes.clear();
    bigMesh = RenderMesh{};
    DrainAllUploads(*host, mgr, backend);
    EXPECT_EQ(mgr.GetTelemetry().residentMeshes, 0u);
    EXPECT_EQ(mgr.GetTelemetry().geometryPoolUsedBytes, 0u);
    EXPECT_EQ(mgr.GetTelemetry().geometryDedicatedBuffers, 0u);

    frameCtx.reset();
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, UnifiedGeometryPoolDedicatedCapacityAndDoubleFreeProtection)
{
    MockRenderBackend         backend;
    UnifiedGeometryPoolConfig cfg;
    cfg.vertexPageBytes = 1024u;
    cfg.indexPageBytes  = 512u;
    UnifiedGeometryPool pool(backend, cfg);

    const auto pooled = std::get<GeometryPoolAllocation>(pool.AllocateVertices(128u));
    const auto huge   = std::get<GeometryPoolAllocation>(pool.AllocateVertices(2048u));
    EXPECT_LE(pool.UsedBytes(), pool.CapacityBytes());
    EXPECT_EQ(pool.CapacityBytes(), 1024u + 2048u);

    // Duplicate Free on both pooled and dedicated allocations must be safely ignored.
    pool.Free(pooled);
    pool.Free(pooled);
    EXPECT_EQ(pool.UsedBytes(), 2048u);
    EXPECT_EQ(pool.FreeBlockCount(false, 0u), 1u);

    pool.Free(huge);
    pool.Free(huge);
    EXPECT_EQ(pool.UsedBytes(), 0u);
    EXPECT_EQ(pool.DedicatedBufferCount(), 0u);
    EXPECT_EQ(pool.TrimEmptyPages(), 1u);
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
}

TEST(RenderResourceManagerTest, ProtectsMidUploadDestroyOversizedItemDuplicateTemplateAndEvictingMaterial)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);

    RenderResourceBudgetConfig budget;
    budget.maxUploadBytesPerFrame = 128u;
    budget.maxInflightUploadBytes = 128u;
    auto mgrVar                   = RenderResourceManager::Create(backend, threads, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr  = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);
    auto  host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    auto frameCtx = CreateReadyContext(backend);
    ASSERT_TRUE(frameCtx);

    // 1. Mid-upload destroy of a texture must not double-destroy or leak staged GPU image.
    backend.SetAutoCompleteUploads(false);
    {
        RenderTexture tex = host->CreateTexture(MakeTestTexture(16u, 16u, 0x33u, 3u, false), Uuid::CreateWithSeed(701), 1u);
        ASSERT_TRUE(tex.IsValid());
        const TextureResHandle texHandle = tex.GetHandle();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
        ASSERT_TRUE(mgr.HasInflightUploads());
        ASSERT_NE(mgr.FindTextureReadOnly(texHandle), nullptr);

        // Release proxy while upload is still in flight.
        tex = RenderTexture{};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
        CompletePendingUploads(backend);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
        EXPECT_EQ(mgr.FindTextureReadOnly(texHandle), nullptr);
        EXPECT_EQ(mgr.PendingUploadCount(), 0u);
    }

    // 2. Single oversized texture larger than maxInflightUploadBytes (128B) still makes progress when inflight == 0.
    RenderTexture bigTex = host->CreateTexture(MakeTestTexture(8u, 8u, 0x55u, 1u, false), Uuid::CreateWithSeed(702), 1u);
    ASSERT_TRUE(bigTex.IsValid());
    DrainAllUploads(*host, mgr, backend);
    ASSERT_NE(mgr.FindTextureReadOnly(bigTex.GetHandle()), nullptr);
    EXPECT_EQ(mgr.FindTextureReadOnly(bigTex.GetHandle())->state, ResidencyState::RESIDENT);

    // 3. Hot-reload swap keeps old GPU image alive while an intervening frame timeline use is still in flight.
    const ImageHandle oldImg = mgr.FindTextureReadOnly(bigTex.GetHandle())->gpuImage;
    ASSERT_TRUE(oldImg.IsValid());
    const SyncPoint frameUse = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(frameUse.IsValid());
    mgr.RecordTextureUse(bigTex.GetHandle(), frameUse);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadTexture(bigTex, MakeTestTexture(8u, 8u, 0x66u, 1u, false), 2u)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_NE(mgr.FindTextureReadOnly(bigTex.GetHandle())->gpuImage, oldImg);
    EXPECT_TRUE(std::holds_alternative<std::vector<uint8_t>>(backend.ReadMockImage(oldImg)));
    CompleteFramePoint(backend, *frameCtx, frameUse);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReadMockImage(oldImg)));

    // 4. Duplicate CREATE_MATERIAL_TEMPLATE op on an occupied handle fails cleanly without leaking compiled shaders.
    RenderMaterial mat = host->CreateMaterialWithData(MakeTestMaterialData(backend, "dup_a"), Uuid::CreateWithSeed(703), 1u, 1u);
    ASSERT_TRUE(mat.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    const uint32_t shadersBeforeDup = backend.GetLiveResourceCounts().shaders;
    ResourceOp     dupOp;
    dupOp.kind             = ResourceOpKind::CREATE_MATERIAL_TEMPLATE;
    dupOp.materialTemplate = mat.GetHandle();
    dupOp.assetKey         = Uuid::CreateWithSeed(704);
    dupOp.revision         = 2u;
    dupOp.materialData     = MakeTestMaterialData(backend, "dup_b");
    const auto dupRes      = mgr.ApplyResourceOps(std::span<const ResourceOp>(&dupOp, 1u));
    EXPECT_TRUE(std::holds_alternative<FrameError>(dupRes));
    EXPECT_EQ(backend.GetLiveResourceCounts().shaders, shadersBeforeDup);

    // 5. DestroyMaterialInstance on pinned EVICTING instance rejects subsequent hot-reloads and reclaims on timeline completion.
    RenderMaterialInstance inst = mat.CreateInstance(Uuid::CreateWithSeed(804), 1u);
    ASSERT_TRUE(inst.IsValid());
    const MaterialInstanceResHandle instHandle = inst.GetHandle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(host->DrainPendingOps())));
    ASSERT_EQ(mgr.GetTelemetry().residentInstances, 2u);

    const SyncPoint instPin = SubmitPendingFrame(*frameCtx);
    ASSERT_TRUE(instPin.IsValid());
    mgr.RecordMaterialInstanceUse(instHandle, instPin);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.DestroyMaterialInstance(instHandle)));
    EXPECT_EQ(mgr.GetTelemetry().residentInstances, 1u);

    ResourceOp lateReload;
    lateReload.kind             = ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE;
    lateReload.materialInstance = instHandle;
    lateReload.revision         = 3u;
    lateReload.materialData     = MakeTestMaterialData(backend, "dup_a");
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.ApplyResourceOps(std::span<const ResourceOp>(&lateReload, 1u))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_EQ(mgr.GetTelemetry().residentInstances, 1u);

    CompleteFramePoint(backend, *frameCtx, instPin);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));
    EXPECT_EQ(mgr.FindMaterialInstanceReadOnly(instHandle), nullptr);
    EXPECT_EQ(mgr.GetTelemetry().residentInstances, 1u);

    inst   = RenderMaterialInstance{};
    mat    = RenderMaterial{};
    bigTex = RenderTexture{};
    frameCtx.reset();
    host->Close();
    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}
