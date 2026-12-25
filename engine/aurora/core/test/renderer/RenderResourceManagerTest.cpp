#include "resource/PagedSlotMap.h"
#include "resource/RenderResourceManager.h"
#include "resource/UnifiedGeometryPool.h"

#include <common/MockRenderBackend.h>
#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <mutex>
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

    DecodedMeshData MakeTestMesh(uint32_t vertexBytes, uint32_t indexBytes, uint8_t fill, bool retainCpu = false)
    {
        DecodedMeshData data;
        data.vertexSemanticMask = 0x7u;
        data.bounds             = {Vector3(-1.f), Vector3(1.f)};
        data.lods.push_back(MeshLodRange{0u, vertexBytes / 16u, 0u, indexBytes / 4u, 0.f});
        data.vertexBytes.assign(vertexBytes, fill);
        data.indexBytes.assign(indexBytes, fill);
        data.retainCpuGeometry = retainCpu;
        return data;
    }

    ShaderHandle CreateMockShader(MockRenderBackend &backend)
    {
        BackendShaderDesc desc;
        desc.stages.push_back(std::make_shared<ShaderStageArtifact>());
        auto created = backend.CreateShader(desc);
        EXPECT_TRUE(std::holds_alternative<ShaderHandle>(created));
        return std::get<ShaderHandle>(created);
    }

    void DrainAllBackgroundWork(RenderThreadSystem &threads, RenderResourceManager &mgr, MockRenderBackend &backend, uint64_t &serial)
    {
        for (int iter = 0; iter < 32; ++iter) {
            threads.BackgroundPool().WaitIdle();
            ++serial;
            const auto step = mgr.BeginFrameBoundary(serial, backend.PollCompletedSerial());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(step));
            backend.CompleteUpTo(backend.GetLastSubmittedSerial());
            if (mgr.PendingUploadCount() == 0 && threads.AsyncCompletions().PendingCount() == 0 && threads.InFlightBackgroundJobs() == 0) {
                ++serial;
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial, backend.PollCompletedSerial())));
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

TEST(RenderResourceManagerTest, BuiltinFallbacksExistAndSubstituteOnUnloadedLoadingAndFailed)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    auto mgrVar = RenderResourceManager::Create(backend, threads, retire);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    const auto white       = mgr.GetFallbackTexture(FallbackTextureKind::WHITE);
    const auto black       = mgr.GetFallbackTexture(FallbackTextureKind::BLACK);
    const auto flatNormal  = mgr.GetFallbackTexture(FallbackTextureKind::FLAT_NORMAL);
    const auto errorCheck  = mgr.GetFallbackTexture(FallbackTextureKind::ERROR_CHECKER);
    EXPECT_TRUE(white.IsValid());
    EXPECT_TRUE(black.IsValid());
    EXPECT_TRUE(flatNormal.IsValid());
    EXPECT_TRUE(errorCheck.IsValid());
    EXPECT_NE(white, black);

    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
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

    // Failed texture decode transitions to FAILED and still resolves to requested fallback.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        missing, Uuid::CreateWithSeed(1), 1,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Corrupt image payload"};
        })));
    uint64_t serial = 1;
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    const auto *slot = mgr.FindTextureReadOnly(missing);
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->state, ResidencyState::FAILED);
    EXPECT_EQ(mgr.ResolveTextureImage(missing, FallbackTextureKind::ERROR_CHECKER), errorCheck);

    mgr.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, MultiThreadedDecodePackPrepareReadsAndZeroLeakShutdown)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 4, .backgroundWorkers = 4});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    auto mgrVar = RenderResourceManager::Create(backend, threads, retire);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool       pool;
    std::mutex                     collectMutex;
    std::vector<TextureResHandle>  texHandles;
    std::vector<MeshResHandle>     meshHandles;
    std::vector<MaterialInstanceResHandle> instHandles;

    // 4 concurrent Host threads allocate handles simultaneously.
    std::vector<std::thread> allocThreads;
    for (uint32_t t = 0; t < 4u; ++t) {
        allocThreads.emplace_back([&]() {
            std::vector<TextureResHandle>          localTex;
            std::vector<MeshResHandle>             localMesh;
            std::vector<MaterialInstanceResHandle> localInst;
            for (uint32_t i = 0; i < 32u; ++i) {
                localTex.push_back(pool.AllocateTexture());
            }
            for (uint32_t i = 0; i < 16u; ++i) {
                localMesh.push_back(pool.AllocateMesh());
                localInst.push_back(pool.AllocateMaterialInstance());
            }
            std::lock_guard lock(collectMutex);
            texHandles.insert(texHandles.end(), localTex.begin(), localTex.end());
            meshHandles.insert(meshHandles.end(), localMesh.begin(), localMesh.end());
            instHandles.insert(instHandles.end(), localInst.begin(), localInst.end());
        });
    }
    for (auto &th : allocThreads) {
        th.join();
    }
    ASSERT_EQ(texHandles.size(), 128u);
    ASSERT_EQ(meshHandles.size(), 64u);
    ASSERT_EQ(instHandles.size(), 64u);

    // Register 1 shared MaterialTemplate for all 64 instances.
    const auto   tmplHandle  = pool.AllocateMaterialTemplate();
    const auto   placeholder = CreateMockShader(backend);
    const auto   opaquePso   = CreateMockShader(backend);
    const auto   skinnedPso  = CreateMockShader(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RegisterMaterialTemplate(
        tmplHandle, Uuid::CreateWithSeed(900), 1, placeholder,
        {MaterialVariantShaderEntry{Name("opaque"), 0x7u, false, opaquePso},
         MaterialVariantShaderEntry{Name("opaque"), 0x7u, true, skinnedPso}})));

    // Kick off 128 texture decodes + 64 mesh decodes + 64 MaterialParamBlob packs onto RenderBackgroundPool.
    for (size_t i = 0; i < texHandles.size(); ++i) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
            texHandles[i], Uuid::CreateWithSeed(static_cast<uint32_t>(100 + i)), 1,
            [i](BackgroundWorkerContext &ctx) -> std::variant<FrameError, DecodedTextureData> {
                ctx.scratchBuffer.resize(64u);
                return MakeTestTexture(8u, 8u, static_cast<uint8_t>(i & 0xFFu), 1u, (i % 4u) == 0u);
            })));
        mgr.AddTextureRef(texHandles[i]);
    }
    for (size_t i = 0; i < meshHandles.size(); ++i) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMeshLoad(
            meshHandles[i], Uuid::CreateWithSeed(static_cast<uint32_t>(500 + i)), 1,
            [i](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedMeshData> {
                return MakeTestMesh(256u, 128u, static_cast<uint8_t>(i & 0xFFu), false);
            })));
        mgr.AddMeshRef(meshHandles[i]);
    }
    for (size_t i = 0; i < instHandles.size(); ++i) {
        const auto boundTex = texHandles[i * 2u];
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMaterialInstancePack(
            instHandles[i], Uuid::CreateWithSeed(static_cast<uint32_t>(700 + i)), 1, tmplHandle,
            [i, boundTex](BackgroundWorkerContext &) -> std::variant<FrameError, MaterialParamBlob> {
                MaterialParamBlob blob;
                blob.uniformBytes.assign(32u, static_cast<uint8_t>((i + 1u) & 0xFFu));
                blob.textures.push_back(MaterialParamTextureBinding{1u, boundTex, FallbackTextureKind::WHITE, UINT32_MAX});
                return blob;
            })));
    }

    uint64_t serial = 1;
    DrainAllBackgroundWork(threads, mgr, backend, serial);

    const auto telemetry = mgr.GetTelemetry();
    EXPECT_EQ(telemetry.residentTextures, 128u);
    EXPECT_EQ(telemetry.residentMeshes, 64u);
    EXPECT_EQ(telemetry.residentTemplates, 1u);
    EXPECT_EQ(telemetry.residentInstances, 64u);
    EXPECT_EQ(telemetry.cpuDecodeBytes, 0u);
    EXPECT_EQ(telemetry.inflightUploadBytes, 0u);

    // Concurrent lock-free reads across RenderFramePool during active PrepareReadScope; mutations rejected.
    mgr.BeginPrepareReadScope();
    const auto illegalMutation = mgr.BeginFrameBoundary(serial + 1, backend.PollCompletedSerial());
    ASSERT_TRUE(std::holds_alternative<FrameError>(illegalMutation));
    EXPECT_EQ(std::get<FrameError>(illegalMutation).code, FrameErrorCode::INVALID_STATE);

    std::atomic<uint32_t> verifiedReads{0};
    auto                  future = threads.FramePool().Parallel(4u, [&](uint32_t workerIdx, uint32_t, ThreadContext &) {
        for (size_t i = workerIdx; i < instHandles.size(); i += 4u) {
            const auto *inst = mgr.FindMaterialInstanceReadOnly(instHandles[i]);
            if (inst && inst->state == ResidencyState::RESIDENT && inst->params.contentHash != 0 &&
                mgr.ResolveMaterialShader(instHandles[i], Name("opaque"), 0x7u, false) == opaquePso &&
                mgr.ResolveMaterialShader(instHandles[i], Name("opaque"), 0x7u, true) == skinnedPso &&
                mgr.ResolveTextureImage(inst->params.textures[0].texture) != mgr.GetFallbackTexture(FallbackTextureKind::WHITE)) {
                verifiedReads.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    });
    future.wait();
    mgr.EndPrepareReadScope();
    EXPECT_EQ(verifiedReads.load(std::memory_order_relaxed), 64u);

    mgr.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, MultiMipTextureStreamsTailMipPartialResidentBeforeFullResident)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    // 16x16 mip0 = 1024B, 8x8 mip1 = 256B, 4x4 mip2 = 64B -> frame budget 300B admits tail mip2+mip1 first!
    RenderResourceBudgetConfig budget;
    budget.maxUploadBytesPerFrame = 300u;
    budget.maxInflightUploadBytes = 4096u;
    auto mgrVar = RenderResourceManager::Create(backend, threads, retire, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool pool;
    const auto               tex = pool.AllocateTexture();
    mgr.AddTextureRef(tex);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        tex, Uuid::CreateWithSeed(42), 1,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> {
            return MakeTestTexture(16u, 16u, 0x20u, 3u, false);
        })));
    threads.BackgroundPool().WaitIdle();

    // Frame 1 uploads tail mips only (256 + 64 = 320 > 300, so mip2 = 64B admitted first).
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(1, backend.PollCompletedSerial())));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(2, backend.PollCompletedSerial())));
    const auto *slot = mgr.FindTextureReadOnly(tex);
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->state, ResidencyState::PARTIAL_RESIDENT);
    EXPECT_EQ(slot->residentTopMip, 2u);
    EXPECT_EQ(mgr.ResolveTextureImage(tex), slot->gpuImage);

    // Complete remaining higher mips across subsequent frames.
    uint64_t serial = 2;
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
    EXPECT_EQ(slot->residentTopMip, 0u);

    mgr.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(RenderResourceManagerTest, AtomicHotReloadRetiresOldBySerialAndPreservesPriorOnFailure)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    auto mgrVar = RenderResourceManager::Create(backend, threads, retire);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool pool;
    const auto               tex     = pool.AllocateTexture();
    const auto               sibling = pool.AllocateTexture();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        tex, Uuid::CreateWithSeed(10), 1,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(4u, 4u, 0x11u, 1u, true); })));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        sibling, Uuid::CreateWithSeed(11), 1,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(4u, 4u, 0x22u, 1u, false); })));
    mgr.AddTextureRef(tex);
    mgr.AddTextureRef(sibling);

    uint64_t serial = 1;
    DrainAllBackgroundWork(threads, mgr, backend, serial);

    const auto *slot        = mgr.FindTextureReadOnly(tex);
    const auto *siblingSlot = mgr.FindTextureReadOnly(sibling);
    ASSERT_NE(slot, nullptr);
    ASSERT_NE(siblingSlot, nullptr);
    const ImageHandle oldImage          = slot->gpuImage;
    const uint64_t    oldBindingVersion = slot->bindingVersion;
    const ImageHandle siblingImage      = siblingSlot->gpuImage;
    const uint64_t    siblingVersion    = siblingSlot->bindingVersion;

    // Failed hot-reload rev 2 must preserve oldImage and RESIDENT state!
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureHotReload(
        tex, 2,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bad hot reload"};
        })));
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
    EXPECT_EQ(slot->gpuImage, oldImage);
    EXPECT_EQ(slot->bindingVersion, oldBindingVersion);

    // Pin oldImage until pinSerial, then perform successful atomic hot-reload rev 3.
    const uint64_t pinSerial = std::max(serial, backend.GetLastSubmittedSerial()) + 10;
    mgr.PinTexture(tex, pinSerial);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureHotReload(
        tex, 3,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(4u, 4u, 0x99u, 1u, true); })));
    threads.BackgroundPool().WaitIdle();
    // Submit hot-reload upload; while GPU transfer is still in-flight, oldImage remains active!
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 1, backend.PollCompletedSerial())));
    EXPECT_EQ(slot->gpuImage, oldImage);
    const uint64_t uploadSerial = backend.GetLastSubmittedSerial();
    ASSERT_LT(uploadSerial, pinSerial);

    // Completing uploadSerial (< pinSerial) atomically swaps to the new image while keeping oldImage pinned in retirement queue!
    backend.CompleteUpTo(uploadSerial);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 2, uploadSerial)));

    EXPECT_NE(slot->gpuImage, oldImage);
    EXPECT_EQ(slot->revision, 3u);
    EXPECT_EQ(slot->bindingVersion, oldBindingVersion + 1u);
    EXPECT_EQ(mgr.GetTelemetry().hotReloadCount, 1u);
    // Sibling untouched!
    EXPECT_EQ(siblingSlot->gpuImage, siblingImage);
    EXPECT_EQ(siblingSlot->bindingVersion, siblingVersion);
    // Old image still alive in retirement queue before pinSerial completes!
    EXPECT_EQ(retire.PendingCount(), 1u);
    EXPECT_TRUE(std::holds_alternative<std::vector<uint8_t>>(backend.ReadMockImage(oldImage)));

    // Completing pinSerial deterministically retires oldImage and its bindless slot.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(pinSerial + 1, pinSerial)));
    EXPECT_EQ(retire.PendingCount(), 0u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReadMockImage(oldImage)));

    // MaterialTemplate hot-reload updates shared shader without rebuilding MaterialInstances.
    const auto tmpl = pool.AllocateMaterialTemplate();
    const auto inst = pool.AllocateMaterialInstance();
    const auto sh0  = CreateMockShader(backend);
    const auto sh1  = CreateMockShader(backend);
    const auto sh2  = CreateMockShader(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        mgr.RegisterMaterialTemplate(tmpl, Uuid::CreateWithSeed(50), 1, sh0, {MaterialVariantShaderEntry{Name("opaque"), 0, false, sh1}})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMaterialInstancePack(
        inst, Uuid::CreateWithSeed(51), 1, tmpl, [](BackgroundWorkerContext &) -> std::variant<FrameError, MaterialParamBlob> {
            MaterialParamBlob blob;
            blob.uniformBytes = {1, 2, 3, 4};
            return blob;
        })));
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    EXPECT_EQ(mgr.ResolveMaterialShader(inst, Name("opaque")), sh1);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        mgr.HotReloadMaterialTemplate(tmpl, 2, {MaterialVariantShaderEntry{Name("opaque"), 0, false, sh2}}, serial + 5)));
    EXPECT_EQ(mgr.ResolveMaterialShader(inst, Name("opaque")), sh2);
    EXPECT_EQ(retire.PendingCount(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 6, serial + 5)));
    EXPECT_EQ(retire.PendingCount(), 0u);

    mgr.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, ThreeTierBudgetsAndIntrusiveLruEvictOnlyUnreferencedUnpinned)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    // Each 8x8 RGBA8 texture = 256B. Budget holds 2 textures (512B).
    RenderResourceBudgetConfig budget;
    budget.maxCpuDecodeBytes      = 4096u;
    budget.maxUploadBytesPerFrame = 4096u;
    budget.maxInflightUploadBytes = 4096u;
    budget.maxGpuTextureBytes     = 512u;
    budget.maxGpuGeometryBytes    = 512u;

    auto mgrVar = RenderResourceManager::Create(backend, threads, retire, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool pool;
    const auto               tOldest = pool.AllocateTexture();
    const auto               tPinned = pool.AllocateTexture();
    const auto               tPinnedRef = pool.AllocateTexture();
    const auto               tNewest = pool.AllocateTexture();

    auto loadTex = [&](TextureResHandle h, uint32_t seed) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
            h, Uuid::CreateWithSeed(seed), 1,
            [seed](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> {
                return MakeTestTexture(8u, 8u, static_cast<uint8_t>(seed), 1u, true);
            })));
    };

    uint64_t serial = 1;
    // Load tOldest (unreferenced, unpinned) and tPinned (unreferenced, pinned until 100) first.
    loadTex(tOldest, 1);
    loadTex(tPinned, 2);
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    mgr.PinTexture(tPinned, 100u);

    // Load tPinnedRef (refCount == 1) and tNewest (refCount == 0). Total = 1024B > 512B budget.
    loadTex(tPinnedRef, 3);
    mgr.AddTextureRef(tPinnedRef);
    loadTex(tNewest, 4);
    DrainAllBackgroundWork(threads, mgr, backend, serial);

    // tOldest and tNewest (both refCount == 0 & unpinned) are evicted; tPinned (pinnedUntilSerial=100) and tPinnedRef (refCount=1) stay RESIDENT!
    EXPECT_EQ(mgr.FindTextureReadOnly(tOldest)->state, ResidencyState::UNLOADED);
    EXPECT_EQ(mgr.ResolveTextureImage(tOldest, FallbackTextureKind::WHITE), mgr.GetFallbackTexture(FallbackTextureKind::WHITE));
    EXPECT_EQ(mgr.FindTextureReadOnly(tPinned)->state, ResidencyState::RESIDENT);
    EXPECT_EQ(mgr.FindTextureReadOnly(tPinnedRef)->state, ResidencyState::RESIDENT);
    EXPECT_LE(mgr.GetTelemetry().gpuTextureBytes, budget.maxGpuTextureBytes);
    EXPECT_GE(mgr.GetTelemetry().evictedCount, 2u);

    mgr.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().bindless, 0u);
}

TEST(RenderResourceManagerTest, PersistentResourcesAndDeviceLostCleanupLeakZeroHandles)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    auto mgrVar = RenderResourceManager::Create(backend, threads, retire);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    BackendBufferDesc bdesc;
    bdesc.size  = 1024u;
    bdesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    auto bufVar = mgr.CreatePersistentBuffer(bdesc, true);
    ASSERT_TRUE(std::holds_alternative<BufferResHandle>(bufVar));
    const auto bufHandle = std::get<BufferResHandle>(bufVar);

    BackendImageDesc idesc;
    idesc.imageType = ImageType::IMAGE_2D;
    idesc.format    = PixelFormat::RGBA8_UNORM;
    idesc.extent    = {16u, 16u, 1u};
    idesc.usage     = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::STORAGE;
    auto imgVar     = mgr.CreatePersistentImage(idesc, true);
    ASSERT_TRUE(std::holds_alternative<ImageResHandle>(imgVar));
    const auto imgHandle = std::get<ImageResHandle>(imgVar);

    EXPECT_EQ(mgr.GetTelemetry().persistentBuffers, 1u);
    EXPECT_EQ(mgr.GetTelemetry().persistentImages, 1u);
    ASSERT_NE(mgr.FindPersistentBufferReadOnly(bufHandle), nullptr);
    ASSERT_NE(mgr.FindPersistentImageReadOnly(imgHandle), nullptr);

    mgr.PinPersistentBuffer(bufHandle, 5u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.DestroyPersistentBuffer(bufHandle, 3u)));
    EXPECT_EQ(mgr.FindPersistentBufferReadOnly(bufHandle), nullptr);
    EXPECT_EQ(retire.PendingCount(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(4u, 4u)));
    EXPECT_EQ(retire.PendingCount(), 1u); // Still pinned until serial 5.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(6u, 5u)));
    EXPECT_EQ(retire.PendingCount(), 0u);

    // Inject device loss and verify fail-closed + zero-leak teardown.
    backend.InjectDeviceLost("Simulated GPU reset");
    mgr.OnDeviceLost();
    EXPECT_TRUE(mgr.IsDeviceLost());
    const auto rejected = mgr.CreatePersistentBuffer(bdesc);
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::DEVICE_LOST);

    mgr.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(RenderResourceManagerTest, UnifiedGeometryPoolSubAllocationCoalescingOverflowAndSerialRetirement)
{
    MockRenderBackend         backend;
    SerialRetirementQueue     retire;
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

    // Deferred serial retirement keeps sub-range busy until GPU serial completes.
    const auto i0 = std::get<GeometryPoolAllocation>(pool.AllocateIndices(128u));
    const auto i1 = std::get<GeometryPoolAllocation>(pool.AllocateIndices(128u));
    EXPECT_EQ(pool.IndexPageCount(), 1u);
    EXPECT_EQ(i0.buffer, i1.buffer);
    pool.ScheduleFree(i0, retire, 10u);
    pool.ScheduleFree(huge, retire, 10u);
    EXPECT_EQ(retire.Reclaim(9u), 0u);
    EXPECT_EQ(pool.DedicatedBufferCount(), 1u);
    EXPECT_EQ(retire.Reclaim(10u), 2u);
    EXPECT_EQ(pool.DedicatedBufferCount(), 0u);

    // Freeing remaining index block lets TrimEmptyPages reclaim both empty pages.
    pool.Free(i1);
    EXPECT_EQ(pool.TrimEmptyPages(), 2u);
    EXPECT_EQ(pool.VertexPageCount(), 0u);
    EXPECT_EQ(pool.IndexPageCount(), 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);

    // Pending retirements during Shutdown must never crash or leak.
    const auto vPending = std::get<GeometryPoolAllocation>(pool.AllocateVertices(128u));
    pool.ScheduleFree(vPending, retire, 99u);
    pool.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    EXPECT_EQ(retire.FlushAll(), 1u);
}

TEST(RenderResourceManagerTest, RenderResourceManagerPoolsStaticMeshesWithHotReloadAndLruCoalescing)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 2});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    RenderResourceBudgetConfig budget;
    budget.maxGpuGeometryBytes          = 16u * 1024u;
    budget.geometryPool.vertexPageBytes = 4096u;
    budget.geometryPool.indexPageBytes  = 2048u;
    budget.geometryPool.vertexAlignment = 16u;
    budget.geometryPool.indexAlignment  = 4u;

    auto mgrVar = RenderResourceManager::Create(backend, threads, retire, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool   pool;
    std::vector<MeshResHandle> meshes;
    for (uint32_t i = 0; i < 16u; ++i) {
        const auto h = pool.AllocateMesh();
        meshes.push_back(h);
        mgr.AddMeshRef(h);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMeshLoad(
            h, Uuid::CreateWithSeed(1000u + i), 1u,
            [i](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedMeshData> {
                return MakeTestMesh(192u, 96u, static_cast<uint8_t>(0x30u + i), false);
            })));
    }
    // Also load 1 oversized mesh (> 4096B vertex page) to verify dedicated overflow fallback.
    const auto bigMesh = pool.AllocateMesh();
    mgr.AddMeshRef(bigMesh);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMeshLoad(
        bigMesh, Uuid::CreateWithSeed(2000u), 1u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedMeshData> { return MakeTestMesh(6144u, 256u, 0xAAu, false); })));

    uint64_t serial = 1;
    DrainAllBackgroundWork(threads, mgr, backend, serial);

    const auto telemetry = mgr.GetTelemetry();
    EXPECT_EQ(telemetry.residentMeshes, 17u);
    EXPECT_EQ(telemetry.geometryVertexPages, 1u);
    EXPECT_EQ(telemetry.geometryIndexPages, 1u);
    EXPECT_EQ(telemetry.geometryDedicatedBuffers, 1u);

    // All 16 small meshes share 1 vertex page and 1 index page with bit-exact uploaded bytes at disjoint offsets.
    const auto *firstSlot = mgr.FindMeshReadOnly(meshes[0]);
    ASSERT_NE(firstSlot, nullptr);
    const auto pageVertexBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(firstSlot->vertexBuffer));
    const auto pageIndexBytes  = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(firstSlot->indexBuffer));
    for (uint32_t i = 0; i < 16u; ++i) {
        const auto *slot = mgr.FindMeshReadOnly(meshes[i]);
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

    const auto *bigSlot = mgr.FindMeshReadOnly(bigMesh);
    ASSERT_NE(bigSlot, nullptr);
    EXPECT_EQ(bigSlot->vertexPoolPage, UINT32_MAX);
    EXPECT_EQ(bigSlot->indexPoolPage, 0u);

    // Hot-reload mesh 0 while pinned -> swaps only after GPU upload completes, and retires old sub-range only after pinSerial.
    const uint64_t oldOffset = firstSlot->vertexBufferOffset;
    const uint64_t pinSerial = std::max(serial, backend.GetLastSubmittedSerial()) + 10u;
    mgr.PinMesh(meshes[0], pinSerial);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMeshHotReload(
        meshes[0], 2u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedMeshData> { return MakeTestMesh(192u, 96u, 0xEEu, false); })));
    threads.BackgroundPool().WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 1u, backend.PollCompletedSerial())));
    EXPECT_EQ(firstSlot->vertexBufferOffset, oldOffset);
    const uint64_t meshUploadSerial = backend.GetLastSubmittedSerial();
    ASSERT_LT(meshUploadSerial, pinSerial);
    backend.CompleteUpTo(meshUploadSerial);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 2u, meshUploadSerial)));
    EXPECT_NE(firstSlot->vertexBufferOffset, oldOffset);
    EXPECT_GE(retire.PendingCount(), 1u);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(pinSerial + 1u, pinSerial)));
    EXPECT_EQ(retire.PendingCount(), 0u);
    const auto updatedPageBytes = std::get<std::vector<uint8_t>>(backend.ReadMockBuffer(firstSlot->vertexBuffer));
    EXPECT_EQ(updatedPageBytes[firstSlot->vertexBufferOffset], 0xEEu);

    // Release refs on all meshes and verify LRU evicts & frees sub-ranges under tight budget (total > 16 KiB after adding extra meshes).
    for (const auto h : meshes) {
        mgr.ReleaseMeshRef(h);
    }
    mgr.ReleaseMeshRef(bigMesh);
    const auto extraMesh = pool.AllocateMesh();
    mgr.AddMeshRef(extraMesh);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMeshLoad(
        extraMesh, Uuid::CreateWithSeed(3000u), 1u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedMeshData> { return MakeTestMesh(10240u, 256u, 0x77u, false); })));
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    EXPECT_GE(mgr.GetTelemetry().evictedCount, 1u);
    EXPECT_LE(mgr.GetTelemetry().gpuGeometryBytes, budget.maxGpuGeometryBytes);

    mgr.Shutdown();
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

TEST(RenderResourceManagerTest, ProtectsMidStreamDestroyOversizedItemAndDuplicateTemplate)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    RenderResourceBudgetConfig budget;
    budget.maxUploadBytesPerFrame = 128u;
    budget.maxInflightUploadBytes = 128u;
    auto mgrVar                   = RenderResourceManager::Create(backend, threads, retire, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool pool;
    // 1. Mid-stream destroy of a multi-mip texture must not double-destroy or leak stagedImage.
    const auto tex = pool.AllocateTexture();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        tex, Uuid::CreateWithSeed(701), 1u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(16u, 16u, 0x33u, 3u, false); })));
    threads.BackgroundPool().WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(1u, backend.PollCompletedSerial())));
    ASSERT_GT(mgr.PendingUploadCount(), 0u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.DestroyTexture(tex, 1u)));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(2u, backend.PollCompletedSerial())));
    EXPECT_EQ(mgr.PendingUploadCount(), 0u);

    // 2. Single oversized texture larger than maxInflightUploadBytes (128B) must still make progress when inflight == 0.
    const auto bigTex = pool.AllocateTexture();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        bigTex, Uuid::CreateWithSeed(702), 1u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(8u, 8u, 0x55u, 1u, false); })));
    uint64_t serial = 2u;
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    ASSERT_NE(mgr.FindTextureReadOnly(bigTex), nullptr);
    EXPECT_EQ(mgr.FindTextureReadOnly(bigTex)->state, ResidencyState::RESIDENT);

    // 3. Duplicate RegisterMaterialTemplate on an already-registered handle must be rejected without leaking shaders.
    const auto tmpl = pool.AllocateMaterialTemplate();
    const auto sh0  = CreateMockShader(backend);
    const auto sh1  = CreateMockShader(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RegisterMaterialTemplate(tmpl, Uuid::CreateWithSeed(703), 1u, sh0, {})));
    const auto dup = mgr.RegisterMaterialTemplate(tmpl, Uuid::CreateWithSeed(704), 2u, sh1, {});
    EXPECT_TRUE(std::holds_alternative<FrameError>(dup));
    (void)backend.DestroyShader(sh1);

    mgr.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
}

TEST(RenderResourceManagerTest, ProtectsMidStreamEvictionInterveningHotReloadAndEvictingMaterial)
{
    MockRenderBackend backend;
    auto              threadsVar = RenderThreadSystem::Create({.frameWorkers = 2, .backgroundWorkers = 1});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsVar));
    auto                 &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsVar);
    SerialRetirementQueue retire;

    RenderResourceBudgetConfig budget;
    budget.maxGpuTextureBytes     = 200u;
    budget.maxUploadBytesPerFrame = 128u;
    budget.maxInflightUploadBytes = 256u;
    auto mgrVar                   = RenderResourceManager::Create(backend, threads, retire, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrVar));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrVar);

    RenderResourceHandlePool pool;
    // 1. Mid-stream PARTIAL_RESIDENT texture with pending mip 0 must NOT be evicted by EvictOverBudget while streaming.
    const auto streamTex = pool.AllocateTexture();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        streamTex, Uuid::CreateWithSeed(801), 1u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(16u, 16u, 0x41u, 3u, false); })));
    threads.BackgroundPool().WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(1u, backend.PollCompletedSerial())));
    ASSERT_GT(mgr.PendingUploadCount(), 0u);
    const ImageHandle streamImg = mgr.FindTextureReadOnly(streamTex)->gpuImage;
    ASSERT_TRUE(streamImg.IsValid());
    // Complete mip 2/1 upload while over-budget with mip 0 still pending; must NOT evict streamImg mid-stream!
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(2u, backend.PollCompletedSerial())));
    ASSERT_NE(mgr.FindTextureReadOnly(streamTex), nullptr);
    EXPECT_EQ(mgr.FindTextureReadOnly(streamTex)->gpuImage, streamImg);
    EXPECT_EQ(mgr.GetTelemetry().evictedCount, 0u);
    // Keep referenced while completing remaining mip so it stays RESIDENT without post-completion eviction.
    mgr.AddTextureRef(streamTex);
    uint64_t serial = 3u;
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    ASSERT_NE(mgr.FindTextureReadOnly(streamTex), nullptr);
    EXPECT_EQ(mgr.FindTextureReadOnly(streamTex)->state, ResidencyState::RESIDENT);
    mgr.ReleaseTextureRef(streamTex);

    // 2. Evicted texture (no GPU handle) hot-reloaded to rev=2 must update revision and reach RESIDENT (not strand).
    const auto texA = pool.AllocateTexture();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
        texA, Uuid::CreateWithSeed(802), 1u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(8u, 8u, 0x11u, 1u, false); })));
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    // texA is unreferenced and > 200B budget (256B), so EvictOverBudget evicts it!
    ASSERT_NE(mgr.FindTextureReadOnly(texA), nullptr);
    EXPECT_EQ(mgr.FindTextureReadOnly(texA)->state, ResidencyState::UNLOADED);
    mgr.AddTextureRef(texA);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureHotReload(
        texA, 2u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(8u, 8u, 0x22u, 1u, false); })));
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    ASSERT_NE(mgr.FindTextureReadOnly(texA), nullptr);
    EXPECT_EQ(mgr.FindTextureReadOnly(texA)->state, ResidencyState::RESIDENT);
    EXPECT_EQ(mgr.FindTextureReadOnly(texA)->revision, 2u);

    // 3. Hot-reload swap must retire old GPU image at currentSubmitSerial (keeping it alive while intervening frame is in flight).
    const ImageHandle oldImg = mgr.FindTextureReadOnly(texA)->gpuImage;
    ASSERT_TRUE(oldImg.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureHotReload(
        texA, 3u,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> { return MakeTestTexture(8u, 8u, 0x33u, 1u, false); })));
    threads.BackgroundPool().WaitIdle();
    const uint64_t beforeSubmit = backend.GetLastSubmittedSerial();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(beforeSubmit, backend.PollCompletedSerial())));
    const uint64_t uploadSerial = backend.GetLastSubmittedSerial();
    ASSERT_GT(uploadSerial, beforeSubmit);
    // Simulate intervening frame submitted at currentSubmitSerial = uploadSerial + 1 while uploadSerial completes.
    backend.CompleteUpTo(uploadSerial);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(uploadSerial + 1u, uploadSerial)));
    // New image is swapped in, and oldImg MUST still be alive until completedSerial reaches uploadSerial + 1!
    EXPECT_NE(mgr.FindTextureReadOnly(texA)->gpuImage, oldImg);
    EXPECT_TRUE(std::holds_alternative<std::vector<uint8_t>>(backend.ReadMockImage(oldImg)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(uploadSerial + 2u, uploadSerial + 1u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReadMockImage(oldImg)));

    // 4. DestroyMaterialInstance on pinned EVICTING instance ignores late pack completion and rejects new packs.
    const auto tmpl = pool.AllocateMaterialTemplate();
    const auto inst = pool.AllocateMaterialInstance();
    const auto sh   = CreateMockShader(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RegisterMaterialTemplate(tmpl, Uuid::CreateWithSeed(803), 1u, sh, {})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMaterialInstancePack(
        inst, Uuid::CreateWithSeed(804), 1u, tmpl,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, MaterialParamBlob> {
            MaterialParamBlob blob;
            blob.uniformBytes = {1, 2, 3, 4};
            return blob;
        })));
    DrainAllBackgroundWork(threads, mgr, backend, serial);
    ASSERT_EQ(mgr.GetTelemetry().residentInstances, 1u);
    mgr.PinMaterialInstance(inst, serial + 10u);
    // Queue a rev=2 pack, then destroy before draining completion.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestMaterialInstancePack(
        inst, Uuid::CreateWithSeed(804), 2u, tmpl,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, MaterialParamBlob> {
            MaterialParamBlob blob;
            blob.uniformBytes = {5, 6, 7, 8};
            return blob;
        })));
    threads.BackgroundPool().WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.DestroyMaterialInstance(inst)));
    EXPECT_EQ(mgr.GetTelemetry().residentInstances, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.RequestMaterialInstancePack(
        inst, Uuid::CreateWithSeed(804), 3u, tmpl,
        [](BackgroundWorkerContext &) -> std::variant<FrameError, MaterialParamBlob> { return MaterialParamBlob{}; })));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 1u, serial)));
    EXPECT_EQ(mgr.GetTelemetry().residentInstances, 0u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(serial + 11u, serial + 10u)));
    EXPECT_EQ(mgr.FindMaterialInstanceReadOnly(inst), nullptr);
    EXPECT_EQ(mgr.GetTelemetry().residentInstances, 0u);

    mgr.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.shaders, 0u);
}
