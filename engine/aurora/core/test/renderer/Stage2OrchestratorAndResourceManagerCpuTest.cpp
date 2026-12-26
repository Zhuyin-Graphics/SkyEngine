#include "FrameOrchestrator.h"
#include "RenderThreadSystem.h"
#include "graph/FrameGraphBuilder.h"
#include "resource/RenderResourceManager.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/MeshBuilder.h>
#include <common/MockRenderBackend.h>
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

    void CompletePendingUploads(MockRenderBackend &backend)
    {
        const auto records = backend.GetUploadRecords();
        if (!records.empty()) {
            backend.CompleteUploadUpTo(records.back().timelineValue);
        }
    }

    template <class Pred>
    bool PumpResourceManagerUntil(RenderResourceManager &mgr,
                                  MockRenderBackend     &backend,
                                  RenderThreadSystem    &threads,
                                  Pred                 &&pred,
                                  std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        (void)threads;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            (void)mgr.BeginFrameBoundary();
            CompletePendingUploads(backend);
            (void)mgr.BeginFrameBoundary();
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

    class ClearViewportFeature final : public IFrameGraphFeature {
    public:
        explicit ClearViewportFeature(std::string nameStr = "stage2.clear_viewport") : featureName(std::move(nameStr)) {}

        Name GetName() const override { return Name(featureName.c_str()); }

        FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &payload) override
        {
            for (const ViewportId vp : payload.outputs) {
                const auto out = context.GetOutput(vp);
                if (!out) {
                    continue;
                }
                ClearImagePass clear;
                clear.image      = out->color;
                clear.color      = ClearValue(0.2f, 0.4f, 0.6f, 1.0f);
                clear.sideEffect = true;
                if (const auto res = context.ClearImage(std::move(clear)); std::holds_alternative<FrameError>(res)) {
                    return res;
                }
                if (const auto res = context.Export(out->color); std::holds_alternative<FrameError>(res)) {
                    return res;
                }
            }
            return FrameOperationComplete{};
        }

    private:
        std::string featureName;
    };

    class HoldingFrameContext final : public IFrameContext {
    public:
        explicit HoldingFrameContext(std::unique_ptr<IFrameContext> innerCtx) : inner(std::move(innerCtx)) {}

        void HoldDispatchOrdinal(uint32_t ordinal)
        {
            std::lock_guard lock(mutex);
            holdOrdinal = ordinal;
            heldReached = false;
            released    = false;
        }

        bool WaitUntilHeld(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
        {
            std::unique_lock lock(mutex);
            return cv.wait_for(lock, timeout, [&]() { return heldReached; });
        }

        void Release()
        {
            std::function<void()> cb;
            {
                std::lock_guard lock(mutex);
                released    = true;
                holdOrdinal = 0u;
                cb          = completionNotify;
            }
            cv.notify_all();
            if (cb) {
                cb();
            }
        }

        BeginBackendSlotResult BeginSlot() noexcept override { return inner->BeginSlot(); }
        std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept override
        {
            return inner->AllocateFrameUpload(slot, size, alignment);
        }
        FrameCompileResult Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override
        {
            return inner->Compile(slot, std::move(graph));
        }
        FrameDispatchResult Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool) noexcept override
        {
            auto res = inner->Dispatch(compiled, workerPool);
            if (const auto *ticket = std::get_if<EncodingTicket>(&res)) {
                const uint32_t ordinal = dispatchCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                std::lock_guard lock(mutex);
                if (holdOrdinal != 0u && ordinal == holdOrdinal) {
                    heldSessionId = ticket->sessionId;
                    heldReached   = true;
                    cv.notify_all();
                }
            }
            return res;
        }
        FrameCollectResult TryCollect(const EncodingTicket &ticket) noexcept override
        {
            {
                std::lock_guard lock(mutex);
                if (heldSessionId != 0u && ticket.sessionId == heldSessionId && !released) {
                    return FramePending{};
                }
            }
            return inner->TryCollect(ticket);
        }
        FrameOperationResult Cancel(const EncodingTicket &ticket) noexcept override { return inner->Cancel(ticket); }
        FrameSubmitResult Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                 std::span<const SurfacePresentItem> presents,
                                 std::span<const ReadbackRequest>    readbacks) noexcept override
        {
            return inner->Submit(recorded, presents, readbacks);
        }
        FrameOperationResult           Discard(BackendFrameSlot slot) noexcept override { return inner->Discard(slot); }
        size_t                         PollCompleted(std::span<FrameCompletion> destination) noexcept override { return inner->PollCompleted(destination); }
        std::vector<CompletedReadback> ConsumeReadbacks() noexcept override { return inner->ConsumeReadbacks(); }
        TimelineId                     GetTimelineId() const noexcept override { return inner->GetTimelineId(); }
        uint64_t                       ExpectedValue(BackendFrameSlot slot) const noexcept override { return inner->ExpectedValue(slot); }
        uint64_t                       CompletedValue() const noexcept override { return inner->CompletedValue(); }
        FrameOperationResult           TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override
        {
            return inner->TrackBuffer(handle, initial);
        }
        FrameOperationResult TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept override
        {
            return inner->TrackImage(handle, initial);
        }
        std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept override
        {
            return inner->GetBufferState(handle);
        }
        std::variant<FrameError, TrackedImageStateSnapshot> GetImageState(ImageHandle handle) const noexcept override
        {
            return inner->GetImageState(handle);
        }
        FrameOperationResult UntrackBuffer(BufferHandle handle) noexcept override { return inner->UntrackBuffer(handle); }
        FrameOperationResult UntrackImage(ImageHandle handle) noexcept override { return inner->UntrackImage(handle); }
        void                 SetCompletionNotify(std::function<void()> callback) override
        {
            {
                std::lock_guard lock(mutex);
                completionNotify = callback;
            }
            inner->SetCompletionNotify(std::move(callback));
        }
        bool SetGpuProfilingEnabled(bool enabled) noexcept override { return inner->SetGpuProfilingEnabled(enabled); }
        bool IsGpuProfilingEnabled() const noexcept override { return inner->IsGpuProfilingEnabled(); }
        void WaitIdle() noexcept override { inner->WaitIdle(); }

    private:
        std::unique_ptr<IFrameContext> inner;
        std::mutex                     mutex;
        std::condition_variable        cv;
        std::atomic<uint32_t>          dispatchCount{0};
        uint32_t                       holdOrdinal   = 0u;
        uint64_t                       heldSessionId = 0u;
        bool                           heldReached   = false;
        bool                           released      = false;
        std::function<void()>          completionNotify;
    };

    std::unique_ptr<FramePacket> MakeFeaturePacket(uint64_t                   seq,
                                                   Name                       featureName,
                                                   std::vector<ViewportId>    outputs,
                                                   std::vector<RenderCommand> cmds      = {},
                                                   std::vector<ViewportId>    readbacks = {})
    {
        auto pkt       = std::make_unique<FramePacket>();
        pkt->sequence  = seq;
        pkt->commands  = std::move(cmds);
        pkt->readbacks = std::move(readbacks);
        FrameExtensionPayload ext;
        ext.feature = featureName;
        ext.outputs = std::move(outputs);
        pkt->extensions.push_back(std::move(ext));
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
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    constexpr uint32_t kWidth  = 8u;
    constexpr uint32_t kHeight = 8u;
    RenderTexture      tex     = host->CreateTexture(MakePatternRgba8Texture(kWidth, kHeight), Uuid::Create(), 1u);
    ASSERT_TRUE(tex.IsValid());
    const TextureResHandle texHandle = tex.GetHandle();

    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, [&]() {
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

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.UpdateTextureSubRegion(texHandle, sub)));
    CompletePendingUploads(backend);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.BeginFrameBoundary()));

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
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    CompletePendingUploads(backend);
    (void)mgr.BeginFrameBoundary();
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
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.buffers, 0u);
}

TEST(Stage2ResourceManagerCpuTest, UpdateTextureSubRegionRejectsInvalidOutOfBoundsAndPrepareScopeMutations)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 1u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto          host = RenderResourceHost::Create();
    RenderTexture tex  = host->CreateTexture(MakePatternRgba8Texture(8u, 8u), Uuid::Create(), 1u);
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, [&]() {
        const auto *slot = mgr.FindTextureReadOnly(tex.GetHandle());
        return slot != nullptr && slot->state == ResidencyState::RESIDENT;
    }));

    const ImageHandle          imgHandle = mgr.FindTextureReadOnly(tex.GetHandle())->gpuImage;
    const std::vector<uint8_t> snapshot  = std::get<std::vector<uint8_t>>(backend.ReadMockImage(imgHandle));

    auto goodPixels = std::make_shared<std::vector<uint8_t>>(4u * 4u * 4u, 0xFFu);

    // Invalid handle.
    {
        TextureSubRegionUpdate valid{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, goodPixels};
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(TextureResHandle{}, valid)));
    }
    // Null and empty pixels.
    {
        TextureSubRegionUpdate nullPx{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, nullptr};
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), nullPx)));
        TextureSubRegionUpdate emptyPx{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, std::make_shared<std::vector<uint8_t>>()};
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), emptyPx)));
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
            EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), bad)));
        }
    }
    // Mutating during active Prepare read scope must fail explicitly.
    {
        TextureSubRegionUpdate valid{{0, 0, 0}, {2u, 2u, 1u}, 0u, 0u, 8u, goodPixels};
        mgr.BeginPrepareReadScope();
        EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UpdateTextureSubRegion(tex.GetHandle(), valid)));
        mgr.EndPrepareReadScope();
    }

    // All rejected attempts left the GPU image bytes untouched.
    EXPECT_EQ(std::get<std::vector<uint8_t>>(backend.ReadMockImage(imgHandle)), snapshot);

    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(Stage2ResourceManagerCpuTest, SubscribeCpuGeometryRefCountedLifecycleAndDefaultImmediateRelease)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    auto mgrRes = RenderResourceManager::Create(backend, threads);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

    // Default upload releases CPU geometry immediately.
    RenderMesh mesh = host->CreateMesh(MakeCubeMesh(2.0f), Uuid::Create(), 1u);
    ASSERT_TRUE(mesh.IsValid());
    const MeshResHandle meshHandle = mesh.GetHandle();

    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, [&]() {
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
    {
        auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, [&]() { return mgr.GetCpuGeometry(meshHandle) != nullptr; }));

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
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    EXPECT_NE(mgr.GetCpuGeometry(meshHandle), nullptr);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    EXPECT_NE(mgr.GetCpuGeometry(meshHandle), nullptr);
    EXPECT_NE(mesh.GetCpuGeometry(), nullptr);

    // Second unsubscribe drops refcount to 0 and releases CpuPickableGeometry.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    EXPECT_EQ(mgr.GetCpuGeometry(meshHandle), nullptr);
    EXPECT_EQ(mesh.GetCpuGeometry(), nullptr);
    EXPECT_TRUE(std::holds_alternative<FrameError>(mgr.UnsubscribeCpuGeometry(meshHandle)));

    // Subscribing before upload completes populates CpuPickableGeometry once upload finishes.
    RenderMesh preSub = host->CreateMesh(MakeCubeMesh(4.0f), Uuid::Create(), 1u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(preSub.SubscribeCpuGeometry()));
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, [&]() {
        const auto *slot = mgr.FindMeshReadOnly(preSub.GetHandle());
        return slot != nullptr && slot->state == ResidencyState::RESIDENT && mgr.GetCpuGeometry(preSub.GetHandle()) != nullptr;
    }));
    const auto preGeo = preSub.GetCpuGeometry();
    ASSERT_NE(preGeo, nullptr);
    EXPECT_NEAR(preGeo->bounds.max.x, 2.f, 1e-4f);

    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
    threads.Shutdown();
    EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(Stage2ResourceManagerCpuTest, ApplyResourceOpsFullLifecyclePoolAndZeroLeaks)
{
    MockRenderBackend backend;
    auto              threadsRes = RenderThreadSystem::Create({.frameWorkers = 2u});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threadsRes));
    auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(threadsRes);

    RenderResourceBudgetConfig budget;
    budget.geometryPool.enabled         = true;
    budget.geometryPool.vertexPageBytes = 64u * 1024u;
    budget.geometryPool.indexPageBytes  = 32u * 1024u;

    auto mgrRes = RenderResourceManager::Create(backend, threads, budget);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mgrRes));
    auto &mgr = *std::get<std::unique_ptr<RenderResourceManager>>(mgrRes);

    auto host = RenderResourceHost::Create();
    mgr.SetResourceHost(host);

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
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    ASSERT_TRUE(PumpResourceManagerUntil(mgr, backend, threads, [&]() {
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
    {
        const auto ops = host->DrainPendingOps();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr.ApplyResourceOps(ops)));
    }
    CompletePendingUploads(backend);
    (void)mgr.BeginFrameBoundary();

    mgr.Shutdown();
    backend.CompleteAll();
    (void)backend.ReclaimRetired();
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
    MockRenderBackend backend;
    auto              innerCtxVar = backend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(innerCtxVar));
    HoldingFrameContext gatedCtx(std::move(std::get<std::unique_ptr<IFrameContext>>(innerCtxVar)));
    gatedCtx.HoldDispatchOrdinal(1u);

    FrameOrchestratorInit init;
    init.inflightFrames        = 1u;
    init.maxInflightEncodes    = 1u;
    init.maxPendingPackets     = 1u;
    init.maxOutstandingPackets = 2u;
    init.frameWorkers          = 2u;
    init.externalFrameContext  = &gatedCtx;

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

    auto                  feature = std::make_shared<ClearViewportFeature>();
    const RenderFeatureId featId{0u, 1u};
    const SceneId         scene{0u, 1u};
    const ViewportId      vp{0u, 1u};
    const ViewId          view{0u, 1u};
    ViewDesc              vd;
    vd.scene  = scene;
    vd.output = vp;

    auto p1 = MakeFeaturePacket(1u, feature->GetName(), {vp},
                                {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                                 CreateView{view, vd}});
    p1->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    EXPECT_EQ(p1, nullptr);
    ASSERT_TRUE(gatedCtx.WaitUntilHeld());

    // Fill the 1-slot pending queue with packet 2 while Frame 1 is actively encoding.
    auto p2 = MakeFeaturePacket(2u, feature->GetName(), {vp});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);

    // Enqueue SubscribeCpuGeometry + UpdateSubRegion right before a BUSY submission.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
    TextureSubRegionUpdate sub;
    sub.offset = {1, 1, 0};
    sub.extent = {2u, 2u, 1u};
    sub.pixels = std::make_shared<std::vector<uint8_t>>(16u, 0xABu);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(sub)));

    auto  p3      = MakeFeaturePacket(3u, feature->GetName(), {vp});
    auto *rawP3   = p3.get();
    auto  busyRes = orch.TrySubmit(p3);
    EXPECT_EQ(busyRes.status, PacketSubmitStatus::BUSY);
    EXPECT_EQ(p3.get(), rawP3); // Caller packet preserved intact on BUSY.

    // Release Frame 1 and retry Frame 3; ops queued before BUSY must NOT be lost.
    gatedCtx.Release();

    ASSERT_TRUE(WaitUntil([&]() {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        (void)DrainEvents(orch);
        if (p3) {
            return orch.TrySubmit(p3).status == PacketSubmitStatus::ACCEPTED;
        }
        return true;
    }));

    ASSERT_TRUE(WaitUntil([&]() {
        backend.CompleteUpTo(backend.GetLastSubmittedSerial());
        (void)DrainEvents(orch);
        return orch.GetTelemetry().completedFrames >= 3u && mesh.GetCpuGeometry() != nullptr;
    }));
    ASSERT_NE(mesh.GetCpuGeometry(), nullptr);
    EXPECT_EQ(mesh.GetCpuGeometry()->positions.size(), 24u);

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
    EXPECT_TRUE(host->IsClosed());
    gatedCtx.WaitIdle();
    const auto live = backend.GetLiveResourceCounts();
    EXPECT_EQ(live.buffers, 0u);
    EXPECT_EQ(live.images, 0u);
    EXPECT_EQ(live.surfaces, 0u);
}

TEST(Stage2FrameOrchestratorCpuTest, OverlapsPrepareAndEncodeWithZeroIdleWakeupsAndStrictOrder)
{
    MockRenderBackend backend;
    auto              innerCtxVar = backend.CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(innerCtxVar));
    HoldingFrameContext gatedCtx(std::move(std::get<std::unique_ptr<IFrameContext>>(innerCtxVar)));
    gatedCtx.HoldDispatchOrdinal(1u);

    FrameOrchestratorInit init;
    init.inflightFrames       = 2u;
    init.maxInflightEncodes   = 2u;
    init.maxPendingPackets    = 4u;
    init.frameWorkers         = 3u;
    init.externalFrameContext = &gatedCtx;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    // Zero idle wakeups before work arrives.
    const uint64_t wakesBefore = orch.GetTelemetry().wakeCount;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_EQ(orch.GetTelemetry().wakeCount, wakesBefore);

    auto                  feature = std::make_shared<ClearViewportFeature>();
    const RenderFeatureId featId{0u, 1u};
    const SceneId         scene{0u, 1u};
    const ViewportId      vp{0u, 1u};
    const ViewId          view{0u, 1u};
    ViewDesc              vd;
    vd.scene  = scene;
    vd.output = vp;

    auto p1 = MakeFeaturePacket(1u, feature->GetName(), {vp},
                                {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {8, 8}, PixelFormat::RGBA8_UNORM, 0}},
                                 CreateView{view, vd}});
    p1->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
    ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(gatedCtx.WaitUntilHeld());

    // Submit Frame 2 while Frame 1 is encoding; Coordinator overlaps Prepare(2) with Encode(1).
    auto p2 = MakeFeaturePacket(2u, feature->GetName(), {vp}, {CreateRenderEntity{{scene, {0u, 1u}}}});
    ASSERT_EQ(orch.TrySubmit(p2).status, PacketSubmitStatus::ACCEPTED);
    ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().overlappedPrepareCount >= 1u; }));

    gatedCtx.Release();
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
    gatedCtx.WaitIdle();
    EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
}

TEST(Stage2FrameOrchestratorCpuTest, PartialOneElementPollEventsNeverStarvesTrySubmit)
{
    MockRenderBackendConfig cfg;
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    FrameOrchestratorInit init;
    init.inflightFrames     = 2u;
    init.maxInflightEncodes = 2u;
    init.maxPendingPackets  = 2u;
    init.frameWorkers       = 2u;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    auto                  feature = std::make_shared<ClearViewportFeature>();
    const RenderFeatureId featId{0u, 1u};
    const SceneId         scene{0u, 1u};
    const ViewportId      vp{0u, 1u};
    const ViewId          view{0u, 1u};
    ViewDesc              vd;
    vd.scene  = scene;
    vd.output = vp;

    uint32_t completedFrames = 0u;
    for (uint64_t seq = 1u; seq <= 12u; ++seq) {
        std::vector<RenderCommand> cmds;
        if (seq == 1u) {
            cmds = {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                    CreateView{view, vd}};
        }
        auto pkt = MakeFeaturePacket(seq, feature->GetName(), {vp}, std::move(cmds));
        if (seq == 1u) {
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        }
        ASSERT_TRUE(WaitUntil([&]() {
            // Poll at most ONE event per call to verify no receipt starvation.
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

TEST(Stage2FrameOrchestratorCpuTest, MinimizedWindowSkipsAcquireWithoutBlockingReadbackAndRuntimeSwitchesWork)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2u;
    init.maxInflightEncodes = 2u;
    init.maxPendingPackets  = 4u;
    init.frameWorkers       = 2u;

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

    auto                  feature = std::make_shared<ClearViewportFeature>();
    const RenderFeatureId featId{0u, 1u};
    const SceneId         scene{0u, 1u};
    const ViewportId      winVp{0u, 1u};
    const ViewportId      offVp{1u, 1u};
    const ViewId          winView{0u, 1u};
    const ViewId          offView{1u, 1u};
    ViewDesc              wd;
    wd.scene  = scene;
    wd.output = winVp;
    ViewDesc od;
    od.scene  = scene;
    od.output = offVp;

    auto p1 = MakeFeaturePacket(1u, feature->GetName(), {winVp, offVp},
                                {CreateScene{scene, {}},
                                 CreateViewport{winVp, {ViewportKind::NATIVE_WINDOW, {0, 0}, PixelFormat::BGRA8_UNORM, 1}},
                                 CreateViewport{offVp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}},
                                 CreateView{winView, wd}, CreateView{offView, od}},
                                {offVp});
    p1->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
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

TEST(Stage2FrameOrchestratorCpuTest, DeviceLostClosesResourceHostTransitionsFailedThenStoppedWithZeroLeaks)
{
    MockRenderBackend     backend;
    FrameOrchestratorInit init;
    init.inflightFrames     = 2u;
    init.maxInflightEncodes = 2u;
    init.maxPendingPackets  = 4u;
    init.frameWorkers       = 2u;

    RenderMesh                        lingeringMesh;
    RenderTexture                     lingeringTex;
    RenderMaterial                    lingeringMat;
    RenderMaterialInstance            lingeringInst;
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

        auto                  feature = std::make_shared<ClearViewportFeature>();
        const RenderFeatureId featId{0u, 1u};
        const SceneId         scene{0u, 1u};
        const ViewportId      vp{0u, 1u};
        auto                  p1 = MakeFeaturePacket(
            1u, feature->GetName(), {vp},
            {CreateScene{scene, {}}, CreateViewport{vp, {ViewportKind::OFFSCREEN, {4, 4}, PixelFormat::RGBA8_UNORM, 0}}});
        p1->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        ASSERT_EQ(orch.TrySubmit(p1).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(WaitUntil([&]() { return orch.GetTelemetry().submittedFrames == 1u; }));

        backend.InjectDeviceLost("Simulated Stage2 DXGI_ERROR_DEVICE_REMOVED");
        // In-flight Frame 1 may already trip FAILED before p2 is submitted, so p2 may be ACCEPTED or REJECTED.
        auto       p2       = MakeFeaturePacket(2u, feature->GetName(), {vp});
        const auto p2Status = orch.TrySubmit(p2).status;
        EXPECT_TRUE(p2Status == PacketSubmitStatus::ACCEPTED || p2Status == PacketSubmitStatus::REJECTED);

        ASSERT_TRUE(WaitUntil([&]() { return orch.GetState() == OrchestratorState::FAILED; }));
        auto p3 = MakeFeaturePacket(3u, feature->GetName(), {vp});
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
