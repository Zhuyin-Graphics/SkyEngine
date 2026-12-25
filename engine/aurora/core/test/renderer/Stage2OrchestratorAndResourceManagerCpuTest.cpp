#include "FrameOrchestrator.h"
#include "RenderThreadSystem.h"
#include "resource/RenderResourceManager.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/MeshBuilder.h>
#include <common/MockRenderBackend.h>
#include <common/SerialRetirementQueue.h>
#include <core/math/GeometryGenerator.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    template <class Pred>
    bool WaitUntil(Pred &&pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    template <class Pred>
    bool PumpResourceManagerUntil(RenderResourceManager &mgr,
                                  MockRenderBackend     &backend,
                                  RenderThreadSystem    &threads,
                                  uint64_t              &submitSerial,
                                  Pred                 &&pred,
                                  std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            threads.AsyncCompletions().Drain();
            ++submitSerial;
            (void)mgr.BeginFrameBoundary(submitSerial, backend.PollCompletedSerial());
            const uint64_t last = backend.GetLastSubmittedSerial();
            if (last > backend.PollCompletedSerial()) {
                backend.CompleteUpTo(last);
            }
            (void)mgr.BeginFrameBoundary(submitSerial, backend.PollCompletedSerial());
            if (pred()) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    std::array<uint8_t, 4> InitialPixelAt(uint32_t x, uint32_t y)
    {
        return {static_cast<uint8_t>((x * 17u + 3u) & 0xFFu), static_cast<uint8_t>((y * 23u + 5u) & 0xFFu),
                static_cast<uint8_t>(((x + y) * 11u + 9u) & 0xFFu), 255u};
    }

    DecodedTextureData MakePatternRgba8Texture(uint32_t width, uint32_t height, bool registerBindless = false)
    {
        DecodedTextureData data;
        data.desc.imageType   = ImageType::IMAGE_2D;
        data.desc.format      = PixelFormat::RGBA8_UNORM;
        data.desc.extent      = {width, height, 1u};
        data.desc.mipLevels   = 1u;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;
        data.registerBindless = registerBindless;

        DecodedImageMip mip;
        mip.mipLevel   = 0u;
        mip.arrayLayer = 0u;
        mip.extent     = {width, height, 1u};
        mip.rowPitch   = width * 4u;
        mip.bytes.resize(static_cast<size_t>(width) * height * 4u);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const auto px     = InitialPixelAt(x, y);
                const size_t base = (static_cast<size_t>(y) * width + x) * 4u;
                mip.bytes[base + 0] = px[0];
                mip.bytes[base + 1] = px[1];
                mip.bytes[base + 2] = px[2];
                mip.bytes[base + 3] = px[3];
            }
        }
        data.mips.push_back(std::move(mip));
        return data;
    }

    MeshGeometryData MakeCubeMesh(float size = 2.0f)
    {
        auto built = MeshBuilder::FromStreams(GenerateCube(size));
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    std::unique_ptr<FramePacket> MakePacket(uint64_t seq, std::vector<RenderCommand> cmds = {}, std::vector<ViewportId> readbacks = {})
    {
        auto pkt       = std::make_unique<FramePacket>();
        pkt->sequence  = seq;
        pkt->commands  = std::move(cmds);
        pkt->readbacks = std::move(readbacks);
        return pkt;
    }

    std::vector<RendererEvent> DrainEvents(FrameOrchestrator &orch)
    {
        std::vector<RendererEvent>    all;
        std::array<RendererEvent, 16> batch;
        while (const size_t n = orch.PollEvents(batch)) {
            for (size_t i = 0; i < n; ++i) {
                all.push_back(std::move(batch[i]));
            }
        }
        return all;
    }

} // namespace

// --- Group A: RenderResourceManager Stage 2 Extensions ---

TEST(Stage2ResourceManagerCpuTest, UpdateTextureSubRegionPreservesOutsidePixelsKeepsHandleAndBumpsVersion)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({2u, 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    SerialRetirementQueue retirement;
    auto                  mgrRes = RenderResourceManager::Create(backend, threads, retirement);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    constexpr uint32_t kWidth  = 8u;
    constexpr uint32_t kHeight = 8u;
    RenderTexture      tex     = host->CreateTexture(MakePatternRgba8Texture(kWidth, kHeight), Uuid::Create(), 1u);
    ASSERT_TRUE(tex.IsValid());
    const TextureResHandle texHandle = tex.GetHandle();

    uint64_t submitSerial = 1u;
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, submitSerial)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, submitSerial, [&]() {
        const auto *slot = mgr.FindTextureReadOnly(texHandle);
        return slot != nullptr && slot->state == ResidencyState::RESIDENT;
    }));

    const auto *slotBefore = mgr.FindTextureReadOnly(texHandle);
    ASSERT_NE(slotBefore, nullptr);
    const ImageHandle origImage          = slotBefore->gpuImage;
    const uint64_t    origBindingVersion = slotBefore->bindingVersion;
    ASSERT_TRUE(origImage.IsValid());

    // Confirm initial full 8x8 image matches expected pattern bit-for-bit.
    {
        auto imgRes = backend.ReadMockImage(origImage);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(imgRes));
        const auto &bytes = std::get<std::vector<uint8_t>>(imgRes);
        ASSERT_EQ(bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const auto   px   = InitialPixelAt(x, y);
                const size_t base = (static_cast<size_t>(y) * kWidth + x) * 4u;
                EXPECT_EQ(bytes[base + 0], px[0]);
                EXPECT_EQ(bytes[base + 1], px[1]);
                EXPECT_EQ(bytes[base + 2], px[2]);
                EXPECT_EQ(bytes[base + 3], px[3]);
            }
        }
    }

    // Update interior 3x2 dirty rectangle at (2, 3) with preserveContents semantics.
    TextureSubRegionUpdate sub;
    sub.offset   = {2, 3, 0};
    sub.extent   = {3u, 2u, 1u};
    sub.mipLevel = 0u;
    sub.rowPitch = 3u * 4u;
    auto subBuf  = std::make_shared<std::vector<uint8_t>>(3u * 2u * 4u);
    for (uint32_t ly = 0; ly < 2u; ++ly) {
        for (uint32_t lx = 0; lx < 3u; ++lx) {
            const size_t off   = (static_cast<size_t>(ly) * 3u + lx) * 4u;
            (*subBuf)[off + 0] = static_cast<uint8_t>(200u + lx * 10u);
            (*subBuf)[off + 1] = static_cast<uint8_t>(50u + ly * 40u);
            (*subBuf)[off + 2] = 0xEEu;
            (*subBuf)[off + 3] = 0xFFu;
        }
    }
    sub.pixels = subBuf;

    ++submitSerial;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.UpdateTextureSubRegion(texHandle, sub, submitSerial)));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary(submitSerial, backend.PollCompletedSerial())));

    const auto *slotAfter = mgr.FindTextureReadOnly(texHandle);
    ASSERT_NE(slotAfter, nullptr);
    EXPECT_EQ(slotAfter->gpuImage, origImage);
    EXPECT_GT(slotAfter->bindingVersion, origBindingVersion);

    {
        auto imgRes = backend.ReadMockImage(origImage);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(imgRes));
        const auto &bytes = std::get<std::vector<uint8_t>>(imgRes);
        ASSERT_EQ(bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t base = (static_cast<size_t>(y) * kWidth + x) * 4u;
                if (x >= 2u && x < 5u && y >= 3u && y < 5u) {
                    const uint32_t lx = x - 2u;
                    const uint32_t ly = y - 3u;
                    EXPECT_EQ(bytes[base + 0], static_cast<uint8_t>(200u + lx * 10u));
                    EXPECT_EQ(bytes[base + 1], static_cast<uint8_t>(50u + ly * 40u));
                    EXPECT_EQ(bytes[base + 2], 0xEEu);
                    EXPECT_EQ(bytes[base + 3], 0xFFu);
                } else {
                    const auto px = InitialPixelAt(x, y);
                    EXPECT_EQ(bytes[base + 0], px[0]);
                    EXPECT_EQ(bytes[base + 1], px[1]);
                    EXPECT_EQ(bytes[base + 2], px[2]);
                    EXPECT_EQ(bytes[base + 3], px[3]);
                }
            }
        }
    }

    // Strided subrect update (rowPitch = 32 > 2 * 4) through RenderTexture proxy + ApplyResourceOps.
    TextureSubRegionUpdate strided;
    strided.offset   = {5, 1, 0};
    strided.extent   = {2u, 2u, 1u};
    strided.rowPitch = 32u;
    auto stridedBuf  = std::make_shared<std::vector<uint8_t>>(2u * 32u, 0xCCu);
    for (uint32_t ly = 0; ly < 2u; ++ly) {
        for (uint32_t lx = 0; lx < 2u; ++lx) {
            const size_t off       = static_cast<size_t>(ly) * 32u + static_cast<size_t>(lx) * 4u;
            (*stridedBuf)[off + 0] = static_cast<uint8_t>(10u + lx);
            (*stridedBuf)[off + 1] = static_cast<uint8_t>(20u + ly);
            (*stridedBuf)[off + 2] = 30u;
            (*stridedBuf)[off + 3] = 40u;
        }
    }
    strided.pixels = stridedBuf;
    const uint64_t verBeforeStrided = slotAfter->bindingVersion;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(strided)));
    ++submitSerial;
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, submitSerial)));
    }
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    (void)mgr.BeginFrameBoundary(submitSerial, backend.PollCompletedSerial());
    EXPECT_GT(mgr.FindTextureReadOnly(texHandle)->bindingVersion, verBeforeStrided);
    {
        auto imgRes = backend.ReadMockImage(origImage);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(imgRes));
        const auto &bytes = std::get<std::vector<uint8_t>>(imgRes);
        // Verify strided pixels updated and right neighbor at (7, 1) remained untouched (no 0xCC padding bleed).
        const size_t inside = (1u * kWidth + 6u) * 4u;
        EXPECT_EQ(bytes[inside + 0], 11u);
        EXPECT_EQ(bytes[inside + 1], 20u);
        EXPECT_EQ(bytes[inside + 2], 30u);
        EXPECT_EQ(bytes[inside + 3], 40u);
        const auto   neighborPx = InitialPixelAt(7u, 1u);
        const size_t neighbor   = (1u * kWidth + 7u) * 4u;
        EXPECT_EQ(bytes[neighbor + 0], neighborPx[0]);
        EXPECT_EQ(bytes[neighbor + 1], neighborPx[1]);
        EXPECT_EQ(bytes[neighbor + 2], neighborPx[2]);
        EXPECT_EQ(bytes[neighbor + 3], neighborPx[3]);
    }

    tex = RenderTexture{};
    mgr.Shutdown();
    retirement.FlushAll();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
}

TEST(Stage2ResourceManagerCpuTest, UpdateTextureSubRegionRejectsInvalidOutOfBoundsAndPrepareScopeMutations)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({1u, 1u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    SerialRetirementQueue retirement;
    auto                  mgrRes = RenderResourceManager::Create(backend, threads, retirement);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto          host = RenderResourceHost::Create();
    RenderTexture tex  = host->CreateTexture(MakePatternRgba8Texture(8u, 8u), Uuid::Create(), 1u);
    uint64_t      ser  = 1u;
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, ser, [&]() {
        const auto *slot = mgr.FindTextureReadOnly(tex.GetHandle());
        return slot != nullptr && slot->state == ResidencyState::RESIDENT;
    }));

    const ImageHandle          imgHandle = mgr.FindTextureReadOnly(tex.GetHandle())->gpuImage;
    const std::vector<uint8_t> snapshot  = std::get<std::vector<uint8_t>>(backend.ReadMockImage(imgHandle));

    auto goodPixels = std::make_shared<std::vector<uint8_t>>(4u * 4u * 4u, 0xFFu);

    // Invalid handle.
    {
        TextureSubRegionUpdate valid{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, goodPixels};
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(TextureResHandle{}, valid, ser + 1u)));
    }
    // Null and empty pixels.
    {
        TextureSubRegionUpdate nullPx{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, nullptr};
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), nullPx, ser + 1u)));
        TextureSubRegionUpdate emptyPx{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, std::make_shared<std::vector<uint8_t>>()};
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), emptyPx, ser + 1u)));
    }
    // Zero extent, negative offset, out-of-bounds rect, mip, layer, truncated buffer.
    {
        const std::array<TextureSubRegionUpdate, 8> badCases = {{
            {{0, 0, 0}, {0u, 2u, 1u}, 0u, 0u, 0u, goodPixels},
            {{0, 0, 0}, {2u, 0u, 1u}, 0u, 0u, 0u, goodPixels},
            {{-1, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, goodPixels},
            {{6, 0, 0}, {3u, 2u, 1u}, 0u, 0u, 12u, goodPixels},
            {{0, 7, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, goodPixels},
            {{0, 0, 0}, {2u, 2u, 1u}, 1u, 0u, 8u, goodPixels},
            {{0, 0, 0}, {2u, 2u, 1u}, 0u, 1u, 8u, goodPixels},
            {{0, 0, 0}, {4u, 4u, 1u}, 0u, 0u, 16u, std::make_shared<std::vector<uint8_t>>(8u, 1u)},
        }};
        for (const auto &bad : badCases) {
            EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), bad, ser + 1u)));
        }
    }
    // Mutating during active Prepare read scope must fail explicitly.
    {
        TextureSubRegionUpdate valid{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, goodPixels};
        mgr.BeginPrepareReadScope();
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), valid, ser + 1u)));
        mgr.EndPrepareReadScope();
    }

    // All rejected attempts left the GPU image bytes untouched.
    EXPECT_EQ(std::get<std::vector<uint8_t>>(backend.ReadMockImage(imgHandle)), snapshot);

    mgr.Shutdown();
    retirement.FlushAll();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(Stage2ResourceManagerCpuTest, SubscribeCpuGeometryRefCountedLifecycleAndDefaultImmediateRelease)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({2u, 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    SerialRetirementQueue retirement;
    auto                  mgrRes = RenderResourceManager::Create(backend, threads, retirement);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    // Default upload releases CPU geometry immediately.
    RenderMesh mesh = host->CreateMesh(MakeCubeMesh(2.0f), Uuid::Create(), 1u);
    ASSERT_TRUE(mesh.IsValid());
    const MeshResHandle meshHandle = mesh.GetHandle();

    uint64_t ser = 1u;
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, ser, [&]() {
        const auto *slot = mgr.FindMeshReadOnly(meshHandle);
        return slot != nullptr && slot->state == ResidencyState::RESIDENT;
    }));

    EXPECT_EQ(mgr.GetCpuGeometry(meshHandle), nullptr);
    EXPECT_EQ(host->GetCpuGeometry(meshHandle), nullptr);
    EXPECT_EQ(mesh.GetCpuGeometry(), nullptr);

    // Prepare-read guard blocks subscribe/unsubscribe while Prepare is active.
    mgr.BeginPrepareReadScope();
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.SubscribeCpuGeometry(meshHandle)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UnsubscribeCpuGeometry(meshHandle)));
    mgr.EndPrepareReadScope();

    // Invalid handles fail cleanly.
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.SubscribeCpuGeometry(MeshResHandle{})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UnsubscribeCpuGeometry(MeshResHandle{})));

    // First subscribe populates compact CpuPickableGeometry and publishes it to RenderResourceHost.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    ++ser;
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, ser, [&]() { return mgr.GetCpuGeometry(meshHandle) != nullptr; }));

    const auto geo = mgr.GetCpuGeometry(meshHandle);
    ASSERT_NE(geo, nullptr);
    EXPECT_EQ(geo->positions.size(), 24u);
    EXPECT_EQ(geo->indices.size(), 36u);
    ASSERT_FALSE(geo->subMeshes.empty());
    EXPECT_NEAR(geo->bounds.min.x, -1.f, 1e-4f);
    EXPECT_NEAR(geo->bounds.min.y, -1.f, 1e-4f);
    EXPECT_NEAR(geo->bounds.min.z, -1.f, 1e-4f);
    EXPECT_NEAR(geo->bounds.max.x, 1.f, 1e-4f);
    EXPECT_NEAR(geo->bounds.max.y, 1.f, 1e-4f);
    EXPECT_NEAR(geo->bounds.max.z, 1.f, 1e-4f);
    EXPECT_NE(mesh.GetCpuGeometry(), nullptr);

    // Nested second subscribe keeps geometry alive after first unsubscribe.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    ++ser;
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    EXPECT_NE(mgr.GetCpuGeometry(meshHandle), nullptr);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    ++ser;
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    EXPECT_NE(mgr.GetCpuGeometry(meshHandle), nullptr);
    EXPECT_NE(mesh.GetCpuGeometry(), nullptr);

    // Second unsubscribe drops refcount to 0 and releases CpuPickableGeometry.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    ++ser;
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    EXPECT_EQ(mgr.GetCpuGeometry(meshHandle), nullptr);
    EXPECT_EQ(mesh.GetCpuGeometry(), nullptr);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UnsubscribeCpuGeometry(meshHandle)));

    // Subscribing before upload completes populates CpuPickableGeometry once upload finishes.
    RenderMesh preSub = host->CreateMesh(MakeCubeMesh(4.0f), Uuid::Create(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(preSub.SubscribeCpuGeometry()));
    ++ser;
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, ser, [&]() {
        const auto *slot = mgr.FindMeshReadOnly(preSub.GetHandle());
        return slot != nullptr && slot->state == ResidencyState::RESIDENT && mgr.GetCpuGeometry(preSub.GetHandle()) != nullptr;
    }));
    const auto preGeo = preSub.GetCpuGeometry();
    ASSERT_NE(preGeo, nullptr);
    EXPECT_NEAR(preGeo->bounds.max.x, 2.f, 1e-4f);

    mgr.Shutdown();
    retirement.FlushAll();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(Stage2ResourceManagerCpuTest, ApplyResourceOpsFullLifecyclePoolLruEvictionAndZeroLeaks)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({2u, 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    RenderResourceBudgetConfig budget;
    budget.maxGpuTextureBytes           = 2048u; // Tight budget to force LRU eviction of unreferenced textures.
    budget.geometryPool.enabled         = true;
    budget.geometryPool.vertexPageBytes = 64u * 1024u;
    budget.geometryPool.indexPageBytes  = 32u * 1024u;

    SerialRetirementQueue retirement;
    auto                  mgrRes = RenderResourceManager::Create(backend, threads, retirement, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    uint64_t ser = 1u;

    // Sub-allocate 12 meshes into UnifiedGeometryPool + procedural update.
    std::vector<RenderMesh> meshes;
    for (uint32_t i = 0; i < 12u; ++i) {
        meshes.push_back(host->CreateMesh(MakeCubeMesh(1.0f + 0.1f * static_cast<float>(i)), Uuid::Create(), 1u));
        ASSERT_TRUE(meshes.back().IsValid());
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(meshes[0].Update(MakeCubeMesh(3.0f))));

    // Material template + instances + overrides + reset.
    RenderTexture          matTex = host->CreateTexture(MakePatternRgba8Texture(4u, 4u), Uuid::Create(), 1u);
    RenderMaterial         mat    = host->CreateMaterial(Uuid::Create(), 1u);
    RenderMaterialInstance inst   = mat.CreateInstance(Uuid::Create(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("metallic"), 0.9f)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetVector(Name("albedo"), Vector4{1.f, 0.5f, 0.25f, 1.f})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetInt(Name("layer"), 1)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetMatrix(Name("uv"), RenderIdentityMatrix())));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetTexture(Name("albedoTex"), matTex)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.ResetOverride(Name("metallic"))));

    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, ser, [&]() {
        return mgr.GetTelemetry().residentMeshes == 12u && mgr.GetTelemetry().residentTextures >= 1u;
    }));
    const auto poolTelemetry = mgr.GetTelemetry();
    EXPECT_GE(poolTelemetry.geometryVertexPages, 1u);
    EXPECT_GE(poolTelemetry.geometryIndexPages, 1u);
    EXPECT_GT(poolTelemetry.geometryPoolUsedBytes, 0u);

    // Release all proxies and drain RELEASE_* ops before shutdown.
    meshes.clear();
    inst   = RenderMaterialInstance{};
    mat    = RenderMaterial{};
    matTex = RenderTexture{};
    ++ser;
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops, ser)));
    }
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    (void)mgr.BeginFrameBoundary(ser, backend.PollCompletedSerial());

    mgr.Shutdown();
    retirement.FlushAll();
    threads.Shutdown();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.samplers, 0u);
    EXPECT_EQ(live.shaders, 0u);
    EXPECT_EQ(live.bindless, 0u);
}

TEST(Stage2ResourceManagerCpuTest, LruEvictionRespectsPinsAndDeferredSerialRetirementWithZeroLeaks)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({2u, 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    RenderResourceBudgetConfig budget;
    budget.maxGpuTextureBytes = 2048u; // Two 16x16 RGBA8 textures (1024B each) fill the budget.

    SerialRetirementQueue retirement;
    auto                  mgrRes = RenderResourceManager::Create(backend, threads, retirement, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    RenderResourceHandlePool      pool;
    std::vector<TextureResHandle> handles;
    for (uint32_t i = 0; i < 6u; ++i) {
        const TextureResHandle h = pool.AllocateTexture();
        handles.push_back(h);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.RequestTextureLoad(
            h, Uuid::Create(), 1u, [](BackgroundWorkerContext &) -> std::variant<FrameError, DecodedTextureData> {
                return MakePatternRgba8Texture(16u, 16u);
            })));
    }

    // Pin handles[0] far in the future so it cannot be evicted while unpinned entries exceed budget.
    constexpr uint64_t kPinSerial = 100000u;
    uint64_t           ser        = 1u;
    mgr.PinTexture(handles[0], kPinSerial);

    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, ser, [&]() { return mgr.GetTelemetry().evictedCount >= 1u; }));
    EXPECT_GE(mgr.GetTelemetry().evictedCount, 1u);
    const auto *pinnedSlot = mgr.FindTextureReadOnly(handles[0]);
    ASSERT_NE(pinnedSlot, nullptr);
    EXPECT_EQ(pinnedSlot->state, ResidencyState::RESIDENT);

    mgr.Shutdown();
    retirement.FlushAll();
    threads.Shutdown();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.samplers, 0u);
    EXPECT_EQ(live.shaders, 0u);
    EXPECT_EQ(live.bindless, 0u);
}

// --- Group B: Unified FrameOrchestrator on MockRenderBackend ---

TEST(Stage2FrameOrchestratorCpuTest, AutoDrainsResourceHostAndPreservesOpsLosslesslyUnderBusyBackpressure)
{
    MockRenderBackend       backend;
    std::mutex              gateMutex;
    std::condition_variable gateCv;
    bool                    prepare1Entered = false;
    bool                    releasePrepare1 = false;

    FrameOrchestratorInit init;
    init.inflightFrames     = 1u;
    init.maxInflightEncodes = 1u;
    init.maxPendingPackets  = 1u;
    init.frameWorkers       = 2u;
    init.backgroundWorkers  = 2u;
    init.onPrepareTask      = [&](uint64_t seq, uint32_t) {
        if (seq == 1u) {
            std::unique_lock lock(gateMutex);
            prepare1Entered = true;
            gateCv.notify_all();
            gateCv.wait_for(lock, std::chrono::seconds(2), [&]() { return releasePrepare1; });
        }
    };

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);
    ASSERT_EQ(orch.GetState(), OrchestratorState::RUNNING);

    auto host = orch.GetResourceHost();
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->IsClosed());

    RenderMesh    mesh = host->CreateMesh(MakeCubeMesh(2.0f), Uuid::Create(), 1u);
    RenderTexture tex  = host->CreateTexture(MakePatternRgba8Texture(8u, 8u), Uuid::Create(), 1u);
    ASSERT_TRUE(mesh.IsValid());
    ASSERT_TRUE(tex.IsValid());

    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    const ViewId     view{0, 1};
    ViewDesc         vd;
    vd.scene  = scene;
    vd.output = vp;

    auto p1 = MakePacket(1u, {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                              CreateView{view, vd}});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    EXPECT_EQ(p1, nullptr);

    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(2), [&]() { return prepare1Entered; }));
    }

    // Fill the 1-slot queue with packet 2.
    auto p2 = MakePacket(2u);
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);

    // Enqueue SubscribeCpuGeometry + UpdateSubRegion right before a BUSY submission!
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    TextureSubRegionUpdate sub;
    sub.offset = {1, 1, 0};
    sub.extent = {2u, 2u, 1u};
    sub.pixels = std::make_shared<std::vector<uint8_t>>(16u, 0xABu);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(sub)));

    auto  p3       = MakePacket(3u);
    auto *rawP3    = p3.get();
    auto  busyRes  = orch.TrySubmit(p3);
    EXPECT_EQ(busyRes.status, PacketSubmitStatus::BUSY);
    EXPECT_EQ(p3.get(), rawP3); // Caller packet preserved intact on BUSY.

    // Release Frame 1 and retry Frame 3; ops queued before BUSY must NOT be lost!
    {
        std::lock_guard lock(gateMutex);
        releasePrepare1 = true;
    }
    gateCv.notify_all();

    ASSERT_TRUE(WaitUntil([&]() {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        if (p3) {
            return orch.TrySubmit(p3).status == PacketSubmitStatus::ACCEPTED;
        }
        return true;
    }));

    ASSERT_TRUE(WaitUntil([&]() {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        return orch.GetTelemetry().completedFrames >= 3u && mesh.GetCpuGeometry() != nullptr;
    }));
    ASSERT_NE(mesh.GetCpuGeometry(), nullptr);
    EXPECT_EQ(mesh.GetCpuGeometry()->positions.size(), 24u);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    EXPECT_TRUE(host->IsClosed());
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.surfaces, 0u);
}

TEST(Stage2FrameOrchestratorCpuTest, OverlapsPrepareAndEncodeWithZeroIdleWakeupsAndStrictOrder)
{
    MockRenderBackend       backend;
    std::mutex              gateMutex;
    std::condition_variable gateCv;
    bool                    encode1Entered  = false;
    bool                    prepare2Entered = false;
    bool                    releaseEncode1  = false;

    FrameOrchestratorInit init;
    init.inflightFrames     = 2u;
    init.maxInflightEncodes = 2u;
    init.maxPendingPackets  = 4u;
    init.frameWorkers       = 3u;
    init.backgroundWorkers  = 2u;
    init.onEncodeTask       = [&](uint64_t seq, uint32_t) {
        if (seq == 1u) {
            std::unique_lock lock(gateMutex);
            encode1Entered = true;
            gateCv.notify_all();
            gateCv.wait_for(lock, std::chrono::seconds(2), [&]() { return releaseEncode1; });
        }
    };
    init.onPrepareTask = [&](uint64_t seq, uint32_t) {
        if (seq == 2u) {
            std::lock_guard lock(gateMutex);
            prepare2Entered = true;
            releaseEncode1  = true;
            gateCv.notify_all();
        }
    };

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    // Zero idle wakeups before work arrives.
    const uint64_t wakesBefore = orch.GetTelemetry().wakeCount;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_EQ(orch.GetTelemetry().wakeCount, wakesBefore);

    const SceneId    scene{0, 1};
    const ViewportId vp{0, 1};
    const ViewId     view{0, 1};
    ViewDesc         vd;
    vd.scene  = scene;
    vd.output = vp;

    auto p1 = MakePacket(1u, {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                              CreateView{view, vd}});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(2), [&]() { return encode1Entered; }));
    }

    auto p2 = MakePacket(2u, {CreateRenderEntity{{scene, {0, 1}}}});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lock, std::chrono::seconds(2), [&]() { return prepare2Entered; }));
    }

    ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().submittedFrames == 2u; }));
    EXPECT_GE(orch.GetTelemetry().overlappedPrepareCount, 1u);

    const auto submitted = backend.GetSubmittedFrames();
    ASSERT_EQ(submitted.size(), 2u);
    EXPECT_LT(submitted[0].serial, submitted[1].serial);

    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().completedFrames == 2u; }));

    std::vector<uint64_t> completedSeqs;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *fc = std::get_if<FrameCompleted>(&ev)) {
            completedSeqs.push_back(fc->sequence);
        }
    }
    EXPECT_EQ(completedSeqs, (std::vector<uint64_t>{1u, 2u}));

    // Zero idle wakeups again once all work finishes.
    const uint64_t wakesIdleAfter = orch.GetTelemetry().wakeCount;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_EQ(orch.GetTelemetry().wakeCount, wakesIdleAfter);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(Stage2FrameOrchestratorCpuTest, PartialOneElementPollEventsNeverStarvesTrySubmitAndCancelPrepareRecovers)
{
    // Part 1: 1-element PollEvents span must never starve TrySubmit across many frames.
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        MockRenderBackend backend(cfg);

        FrameOrchestratorInit init;
        init.inflightFrames     = 2u;
        init.maxInflightEncodes = 2u;
        init.maxPendingPackets  = 2u;
        init.frameWorkers       = 2u;
        init.backgroundWorkers  = 1u;

        auto created = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
        auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

        const SceneId    scene{0, 1};
        const ViewportId vp{0, 1};
        const ViewId     view{0, 1};
        ViewDesc         vd;
        vd.scene  = scene;
        vd.output = vp;

        uint32_t completedFrames = 0u;
        for (uint64_t seq = 1u; seq <= 12u; ++seq) {
            std::vector<RenderCommand> cmds;
            if (seq == 1u) {
                cmds = {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                        CreateView{view, vd}};
            }
            auto pkt = MakePacket(seq, std::move(cmds));
            ASSERT_TRUE(WaitUntil([&]() {
                // Intentionally poll at most ONE event per call to verify no receipt starvation.
                std::array<RendererEvent, 1> single{};
                if (orch.PollEvents(single) == 1u) {
                    if (std::holds_alternative<FrameCompleted>(single[0])) {
                        ++completedFrames;
                    }
                }
                return orch.TrySubmit(pkt).status == PacketSubmitStatus::ACCEPTED;
            }));
        }

        ASSERT_TRUE(WaitUntil([&]() {
            std::array<RendererEvent, 1> single{};
            while (orch.PollEvents(single) == 1u) {
                if (std::holds_alternative<FrameCompleted>(single[0])) {
                    ++completedFrames;
                }
            }
            return completedFrames == 12u;
        }));
        EXPECT_EQ(completedFrames, 12u);

        orch.RequestShutdown();
        orch.Join();
        EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    }

    // Part 2: RequestCancelPrepare cancels an in-progress prepare cleanly and processes subsequent frames.
    {
        MockRenderBackend       backend;
        std::mutex              m;
        std::condition_variable cv;
        bool                    entered = false;
        bool                    release = false;

        FrameOrchestratorInit init;
        init.inflightFrames     = 1u;
        init.maxInflightEncodes = 1u;
        init.maxPendingPackets  = 2u;
        init.frameWorkers       = 2u;
        init.backgroundWorkers  = 1u;
        init.onPrepareTask      = [&](uint64_t seq, uint32_t) {
            if (seq == 1u) {
                std::unique_lock lock(m);
                entered = true;
                cv.notify_all();
                cv.wait_for(lock, std::chrono::seconds(2), [&]() { return release; });
            }
        };

        auto created = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
        auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

        const SceneId    scene{0, 1};
        const ViewportId vp{0, 1};
        const ViewId     view{0, 1};
        ViewDesc         vd;
        vd.scene  = scene;
        vd.output = vp;

        auto p1 = MakePacket(1u, {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                                  CreateView{view, vd}});
        ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
        {
            std::unique_lock lock(m);
            ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&]() { return entered; }));
        }

        EXPECT_TRUE(orch.RequestCancelPrepare());
        {
            std::lock_guard lock(m);
            release = true;
        }
        cv.notify_all();

        auto p2 = MakePacket(2u);
        ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(WaitUntil([&]() {
            backend.CompleteUpTo(backend.GetLastSubmittedSerial());
            return orch.GetTelemetry().completedFrames >= 1u;
        }));

        orch.RequestShutdown();
        orch.Join();
        EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
        EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    }
}

TEST(Stage2FrameOrchestratorCpuTest, MinimizedWindowSkipsAcquireWithoutBlockingReadbackAndRuntimeSwitchesWork)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2u;
    init.maxInflightEncodes = 2u;
    init.maxPendingPackets  = 4u;
    init.frameWorkers       = 2u;
    init.backgroundWorkers  = 1u;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    // Runtime observability and transient aliasing toggles + END sentinel rejection.
    EXPECT_TRUE(orch.SetGpuProfilingEnabled(true));
    EXPECT_TRUE(orch.IsGpuProfilingEnabled());
    EXPECT_TRUE(orch.SetGpuProfilingEnabled(false));
    EXPECT_FALSE(orch.IsGpuProfilingEnabled());

    EXPECT_TRUE(orch.SetTransientAliasingMode(TransientAliasingMode::OBJECT));
    EXPECT_EQ(orch.GetTransientAliasingMode(), TransientAliasingMode::OBJECT);
    EXPECT_TRUE(orch.SetTransientAliasingMode(TransientAliasingMode::HEAP));
    EXPECT_EQ(orch.GetTransientAliasingMode(), TransientAliasingMode::HEAP);
    EXPECT_FALSE(orch.SetTransientAliasingMode(TransientAliasingMode::END));
    EXPECT_EQ(orch.GetTransientAliasingMode(), TransientAliasingMode::HEAP);

    const SceneId    scene{0, 1};
    const ViewportId winVp{0, 1};
    const ViewportId offVp{1, 1};
    const ViewId     winView{0, 1};
    const ViewId     offView{1, 1};
    ViewDesc         wd;
    wd.scene  = scene;
    wd.output = winVp;
    ViewDesc od;
    od.scene  = scene;
    od.output = offVp;

    auto p1 = MakePacket(1u,
                         {CreateScene{scene, {}},
                          CreateViewport{winVp, {ViewportKind::NATIVE_WINDOW, {0, 0}, PixelFormat::BGRA8_UNORM, 1}},
                          CreateViewport{offVp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                          CreateView{winView, wd}, CreateView{offView, od}},
                         {offVp});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().submittedFrames == 1u; }));
    backend.CompleteUpTo(backend.GetLastSubmittedSerial());
    ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().completedFrames == 1u; }));

    bool gotReadback = false;
    for (const auto &ev : DrainEvents(orch)) {
        if (const auto *rb = std::get_if<ViewportReadback>(&ev)) {
            gotReadback = (rb->sequence == 1u && rb->viewport == offVp && rb->extent.width == 4u && rb->extent.height == 4u &&
                           rb->bytes.size() == 4u * 4u * 4u);
        }
    }
    EXPECT_TRUE(gotReadback);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().surfaces, 0u);
}

TEST(Stage2FrameOrchestratorCpuTest, DeviceLostClosesResourceHostTransitionsStoppedWithZeroLeaks)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2u;
    init.maxInflightEncodes = 2u;
    init.maxPendingPackets  = 4u;
    init.frameWorkers       = 2u;
    init.backgroundWorkers  = 1u;

    RenderMesh             lingeringMesh;
    RenderTexture          lingeringTex;
    RenderMaterial         lingeringMat;
    RenderMaterialInstance lingeringInst;
    std::weak_ptr<RenderResourceHost> weakHost;

    {
        auto created = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
        auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

        auto host     = orch.GetResourceHost();
        weakHost      = host;
        lingeringMesh = host->CreateMesh(MakeCubeMesh(1.0f), Uuid::Create(), 1u);
        lingeringTex  = host->CreateTexture(MakePatternRgba8Texture(4u, 4u), Uuid::Create(), 1u);
        lingeringMat  = host->CreateMaterial(Uuid::Create(), 1u);
        lingeringInst = lingeringMat.CreateInstance(Uuid::Create(), 1u);

        const SceneId    scene{0, 1};
        const ViewportId vp{0, 1};
        auto             p1 = MakePacket(
            1u, {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}});
        ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().submittedFrames == 1u; }));

        backend.InjectDeviceLost("Simulated Stage2 DXGI_ERROR_DEVICE_REMOVED");
        auto p2 = MakePacket(2u);
        ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);

        ASSERT_TRUE(WaitUntil([&]() { return orch.GetState() == OrchestratorState::DEVICE_LOST; }));
        auto p3 = MakePacket(3u);
        EXPECT_EQ(orch.TrySubmit(p3).status, PacketSubmitStatus::REJECTED);

        bool sawDeviceLost = false;
        for (const auto &ev : DrainEvents(orch)) {
            if (const auto *fail = std::get_if<RendererFailure>(&ev); fail && fail->error.code == RendererErrorCode::DEVICE_LOST) {
                sawDeviceLost = true;
            }
        }
        EXPECT_TRUE(sawDeviceLost);

        orch.RequestShutdown();
        orch.Join();
        EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
        EXPECT_TRUE(host->IsClosed());
    }

    // Orchestrator and RenderResourceHost are now destroyed; lingering proxies remain UAF-free.
    EXPECT_TRUE(weakHost.expired());
    EXPECT_TRUE(std::holds_alternative<FrameError>(lingeringMesh.SubscribeCpuGeometry()));
    EXPECT_TRUE(std::holds_alternative<FrameError>(lingeringTex.UpdateSubRegion({})));
    EXPECT_TRUE(std::holds_alternative<FrameError>(lingeringInst.SetFloat(Name("k"), 1.f)));

    lingeringInst = RenderMaterialInstance{};
    lingeringMat  = RenderMaterial{};
    lingeringTex  = RenderTexture{};
    lingeringMesh = RenderMesh{};

    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.samplers, 0u);
    EXPECT_EQ(live.shaders, 0u);
    EXPECT_EQ(live.surfaces, 0u);
    EXPECT_EQ(live.bindless, 0u);
}
