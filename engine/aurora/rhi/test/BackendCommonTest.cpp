#include <aurora/rdg/GraphIntervalSet.h>
#include <aurora/rhi/Device.h>
#include <common/BindlessSlotTable.h>
#include <common/FrameGraphArena.h>
#include <common/FrameObjectCache.h>
#include <common/FrameTransientPool.h>
#include <common/FrameUploadArena.h>
#include <common/GraphicsPipelineKey.h>
#include <common/SerialRetirementQueue.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <gtest/gtest.h>
#include <mutex>
#include <thread>
#include <vector>

using namespace sky::aurora;

namespace {

    class DummyShader final : public Shader {
    public:
        const ShaderReflection &GetReflection() const override
        {
            return reflection;
        }

    private:
        ShaderReflection reflection;
    };

    class FakeUploadPageAllocator final : public IUploadPageAllocator {
    public:
        std::variant<FrameError, UploadPage> AllocatePage(uint64_t minBytes) noexcept override
        {
            auto backing = std::make_unique<uint8_t[]>(static_cast<size_t>(minBytes));
            if (!backing)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "OOM"};
            UploadPage page;
            page.mapped   = backing.get();
            page.capacity = minBytes;
            page.pageId   = nextId++;
            storage.emplace(page.pageId, std::move(backing));
            ++allocCalls;
            return page;
        }

        void ReleasePage(UploadPage &page) noexcept override
        {
            storage.erase(page.pageId);
            page.mapped   = nullptr;
            page.capacity = 0;
            ++releaseCalls;
        }

        uint64_t                                             nextId       = 1;
        uint32_t                                             allocCalls   = 0;
        uint32_t                                             releaseCalls = 0;
        std::unordered_map<uint64_t, std::unique_ptr<uint8_t[]>> storage;
    };

    class FakeTransientBuffer final : public Buffer {
    public:
        explicit FakeTransientBuffer(const Descriptor &d) : desc(d) {}
        uint64_t          GetSize() const override { return desc.size; }
        const Descriptor &GetDescriptor() const noexcept override { return desc; }

    private:
        Descriptor desc;
    };

    class FakeTransientImage final : public Image {
    public:
        explicit FakeTransientImage(const Descriptor &d) : desc(d) {}
        const Descriptor &GetDescriptor() const noexcept override { return desc; }

    private:
        Descriptor desc;
    };

    class FakeTransientHeap final : public TransientMemoryHeap {
    public:
        FakeTransientHeap(Device *dev, TransientHeapClass cls, uint64_t sz, uint64_t align, uint32_t bits)
            : dev(dev), cls(cls), sz(sz), align(align), bits(bits)
        {
        }
        Device            *GetDevice() const noexcept override { return dev; }
        TransientHeapClass GetHeapClass() const noexcept override { return cls; }
        uint64_t           GetSize() const noexcept override { return sz; }
        uint64_t           GetAlignment() const noexcept override { return align; }
        uint32_t           GetMemoryTypeBits() const noexcept override { return bits; }

    private:
        Device            *dev   = nullptr;
        TransientHeapClass cls   = TransientHeapClass::BUFFER;
        uint64_t           sz    = 0;
        uint64_t           align = 1;
        uint32_t           bits  = 1;
    };

    class FakeTransientDevice final : public Device {
    public:
        FakeTransientDevice()
        {
            capability.supportsTransientHeapAliasing = true;
        }

        API                     GetAPI() const override { return API::VULKAN; }
        void                    WaitIdle() const override {}
        Fence                  *CreateFence(const Fence::Descriptor &) override { return nullptr; }
        Semaphore              *CreateSema(const Semaphore::Descriptor &) override { return nullptr; }
        Buffer                 *CreateBuffer(const Buffer::Descriptor &desc) override
        {
            ++createBufferCalls;
            return new FakeTransientBuffer(desc);
        }
        Image                  *CreateImage(const Image::Descriptor &desc) override
        {
            ++createImageCalls;
            if (pauseOnCreate) {
                std::unique_lock lock(pauseMutex);
                enteredCreate = true;
                pauseCv.notify_all();
                pauseCv.wait(lock, [&]() { return releaseCreate; });
            }
            return new FakeTransientImage(desc);
        }
        Sampler                *CreateSampler(const Sampler::Descriptor &) override { return nullptr; }
        ResourceGroup          *CreateResourceGroup(const ResourceGroup::Descriptor &) override { return nullptr; }
        DescriptorHeap         *CreateDescriptorHeap(const DescriptorHeap::Descriptor &) override { return nullptr; }
        SwapChain              *CreateSwapChain(const SwapChain::Descriptor &) override { return nullptr; }
        ShaderFunction         *CreateShaderFunction(const ShaderFunction::Descriptor &) override { return nullptr; }
        Shader                 *CreateShader(const Shader::Descriptor &) override { return nullptr; }
        GraphicsPipeline       *CreatePipelineState(const GraphicsPipeline::Descriptor &) override { return nullptr; }
        ComputePipeline        *CreatePipelineState(const ComputePipeline::Descriptor &) override { return nullptr; }
        PixelFormatFeatureFlags GetFormatFeatureFlags(PixelFormat) const override { return {}; }
        std::variant<FrameError, std::unique_ptr<IRenderBackend>> CreateRenderBackend(const RenderBackendInit &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        DirectFrameContext     *CreateDirectFrameContext(const DirectFrameContextInitInfo &) override { return nullptr; }
        Queue                  *GetQueue(QueueType) override { return nullptr; }
        CommandPool            *CreateCommandPool(QueueType) override { return nullptr; }

        TransientMemoryRequirements GetTransientBufferMemoryRequirements(const Buffer::Descriptor &desc) const override
        {
            ++bufferReqCalls;
            return {desc.size, 256, 1u, true};
        }
        TransientMemoryRequirements GetTransientImageMemoryRequirements(const Image::Descriptor &desc) const override
        {
            ++imageReqCalls;
            const uint64_t bytes = uint64_t(desc.extent.width) * desc.extent.height * 4u;
            return {bytes, 65536, 1u, true};
        }
        TransientMemoryHeap *CreateTransientHeap(TransientHeapClass cls, uint64_t size, uint64_t alignment, uint32_t memoryTypeBits) override
        {
            ++createHeapCalls;
            return new FakeTransientHeap(this, cls, size, alignment, memoryTypeBits);
        }
        Buffer *CreateAliasingBuffer(TransientMemoryHeap &, uint64_t, const Buffer::Descriptor &desc) override
        {
            return new FakeTransientBuffer(desc);
        }
        Image *CreateAliasingImage(TransientMemoryHeap &, uint64_t, const Image::Descriptor &desc) override
        {
            return new FakeTransientImage(desc);
        }

        mutable std::atomic<uint32_t> bufferReqCalls{0};
        mutable std::atomic<uint32_t> imageReqCalls{0};
        std::atomic<uint32_t>         createHeapCalls{0};
        std::atomic<uint32_t>         createBufferCalls{0};
        std::atomic<uint32_t>         createImageCalls{0};

        bool                    pauseOnCreate = false;
        std::mutex              pauseMutex;
        std::condition_variable pauseCv;
        bool                    enteredCreate = false;
        bool                    releaseCreate = false;

    protected:
        bool OnInit(const DeviceInit &) override { return true; }
        void UpdateDeviceCaps() override {}
    };

} // namespace

TEST(GraphIntervalSetTest, InsertRemoveCoverAndCoalesce)
{
    std::vector<ImageContentSpan> spans;
    InsertInterval(spans, {10, 20});
    InsertInterval(spans, {30, 40});
    InsertInterval(spans, {20, 30});
    ASSERT_EQ(spans.size(), 1u);
    EXPECT_EQ(spans[0], (ImageContentSpan{10, 40}));
    EXPECT_TRUE(CoversInterval(spans, {15, 35}));
    EXPECT_FALSE(CoversInterval(spans, {5, 15}));
    EXPECT_TRUE(IntervalsOverlap(spans, {39, 50}));
    EXPECT_FALSE(IntervalsOverlap(spans, {40, 50}));

    RemoveInterval(spans, {18, 25});
    ASSERT_EQ(spans.size(), 2u);
    EXPECT_EQ(spans[0], (ImageContentSpan{10, 18}));
    EXPECT_EQ(spans[1], (ImageContentSpan{25, 40}));

    std::vector<BufferHazardInterval> a = {{0, 16, 32}, {0, 0, 16}, {1, 64, 128}};
    CoalesceBufferIntervals(a);
    ASSERT_EQ(a.size(), 2u);
    EXPECT_EQ(a[0], (BufferHazardInterval{0, 0, 32}));
    std::vector<BufferHazardInterval> b = {{0, 32, 64}, {1, 100, 110}};
    EXPECT_TRUE(BufferIntervalSetsOverlap(a, b));
}

TEST(GraphicsPipelineKeyTest, ZeroHeapKeyDistinguishesAllImmutableStatesAndRejectsOverflow)
{
    const ShaderHandle shaderA{0, 1, 1};
    const ShaderHandle shaderB{1, 1, 1};

    RasterDraw draw;
    draw.shader   = shaderA;
    draw.cullMode = CullModeFlagBits::BACK;
    draw.depth    = {true, true, CompareOp::LESS_OR_EQUAL};
    draw.vertices.push_back({{}, 32, VertexInputRate::PER_VERTEX});
    draw.attributes.push_back({0, 0, 0, Format::F_RGB32, "POSITION", 0});

    AttachmentFormat fmt;
    fmt.numColors    = 1;
    fmt.colors[0]    = PixelFormat::RGBA8_UNORM;
    fmt.depthStencil = PixelFormat::D32;
    fmt.sampleCount  = SampleCount::X1;

    GraphicsPipelineKey k1, k2;
    ASSERT_TRUE(GraphicsPipelineKey::TryBuild(draw, fmt, 1, 7, 0, k1));
    ASSERT_TRUE(GraphicsPipelineKey::TryBuild(draw, fmt, 1, 7, 0, k2));
    EXPECT_EQ(k1, k2);
    EXPECT_EQ(k1.hash, k2.hash);

    // Changing any immutable pipeline input changes the key.
    RasterDraw drawDiffBlend = draw;
    drawDiffBlend.blend.blendEn = true;
    GraphicsPipelineKey kBlend;
    ASSERT_TRUE(GraphicsPipelineKey::TryBuild(drawDiffBlend, fmt, 1, 7, 0, kBlend));
    EXPECT_FALSE(k1 == kBlend);

    RasterDraw drawDiffShader = draw;
    drawDiffShader.shader     = shaderB;
    GraphicsPipelineKey kShader;
    ASSERT_TRUE(GraphicsPipelineKey::TryBuild(drawDiffShader, fmt, 1, 7, 0, kShader));
    EXPECT_FALSE(k1 == kShader);

    RasterDraw drawDiffSemantic          = draw;
    drawDiffSemantic.attributes[0].semantic = "NORMAL";
    GraphicsPipelineKey kSem;
    ASSERT_TRUE(GraphicsPipelineKey::TryBuild(drawDiffSemantic, fmt, 1, 7, 0, kSem));
    EXPECT_FALSE(k1 == kSem);

    // Overflow beyond fixed limits is explicitly rejected instead of silently truncated.
    RasterDraw oversized = draw;
    oversized.attributes.resize(GraphicsPipelineKey::MAX_ATTRIBUTES + 1);
    GraphicsPipelineKey kInvalid;
    EXPECT_FALSE(GraphicsPipelineKey::TryBuild(oversized, fmt, 1, 0, 0, kInvalid));

    // FramePipelineKey wraps GraphicsPipelineKey and stays usable with FramePipelineCache.
    FramePipelineKey fp1(draw, fmt, 1, 7, 0, false);
    FramePipelineKey fp2(draw, fmt, 1, 7, 0, false);
    FramePipelineKey fpHeap(draw, fmt, 1, 7, 0, true);
    EXPECT_EQ(fp1, fp2);
    EXPECT_EQ(FramePipelineKeyHash{}(fp1), FramePipelineKeyHash{}(fp2));
    EXPECT_FALSE(fp1 == fpHeap);

    // Invalid FramePipelineKey must be reflexive and bypass FrameObjectCache without corrupting LRU.
    FramePipelineKey fpInvalid1(oversized, fmt, 1, 0, 0, false);
    FramePipelineKey fpInvalid2(oversized, fmt, 1, 0, 0, false);
    EXPECT_FALSE(fpInvalid1.valid);
    EXPECT_EQ(fpInvalid1, fpInvalid2);

    FrameObjectCache<FramePipelineKey, int, FramePipelineKeyHash> cache(2u);
    int                                                            builds = 0;
    auto makeVal = [&builds]() -> std::variant<FrameError, int> { return ++builds; };
    auto r1      = cache.Acquire(fpInvalid1, makeVal);
    auto r2      = cache.Acquire(fpInvalid2, makeVal);
    auto r3      = cache.Acquire(fp1, makeVal);
    auto r4      = cache.Acquire(fpHeap, makeVal);
    EXPECT_TRUE(std::holds_alternative<int>(r1));
    EXPECT_TRUE(std::holds_alternative<int>(r2));
    EXPECT_TRUE(std::holds_alternative<int>(r3));
    EXPECT_TRUE(std::holds_alternative<int>(r4));
    EXPECT_EQ(builds, 4);
    EXPECT_EQ(cache.GetStats().entries, 2u);

    // Slot-remapped resolvedBlends must distinguish otherwise identical FramePipelineKeys.
    AttachmentFormat mrtFmt = fmt;
    mrtFmt.numColors        = 2;
    mrtFmt.colors[0]        = PixelFormat::RGBA8_UNORM;
    mrtFmt.colors[1]        = PixelFormat::RGBA8_UNORM;
    BlendState alphaBlend{};
    alphaBlend.blendEn = true;
    BlendState additiveBlend{};
    additiveBlend.blendEn  = true;
    additiveBlend.dstColor = BlendFactor::ONE;
    const std::array<BlendState, 2> orderAB{alphaBlend, additiveBlend};
    const std::array<BlendState, 2> orderBA{additiveBlend, alphaBlend};
    FramePipelineKey                fpAB(draw, mrtFmt, 1, 7, 0, false, orderAB);
    FramePipelineKey                fpBA(draw, mrtFmt, 1, 7, 0, false, orderBA);
    EXPECT_TRUE(fpAB.valid && fpBA.valid);
    EXPECT_FALSE(fpAB == fpBA);
}

TEST(FrameGraphArenaTest, AlignedAllocationsStringsAndO1Reset)
{
    FrameGraphArena arena(4096, 2);

    auto *val = arena.Construct<uint64_t>(42u);
    ASSERT_NE(val, nullptr);
    EXPECT_EQ(*val, 42u);

    void *aligned64 = arena.Allocate(128, 64);
    ASSERT_NE(aligned64, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned64) % 64u, 0u);

    auto arr = arena.AllocateArray<uint32_t>(32);
    ASSERT_EQ(arr.size(), 32u);
    EXPECT_EQ(arr[0], 0u);

    const auto copied = arena.CopyString("ForwardLightingPass");
    EXPECT_EQ(copied, "ForwardLightingPass");
    EXPECT_EQ(copied.data()[copied.size()], '\0');

    // Invalid alignment or zero bytes returns nullptr.
    EXPECT_EQ(arena.Allocate(0, 16), nullptr);
    EXPECT_EQ(arena.Allocate(16, 3), nullptr);

    // Force multiple pages, then verify Reset trims back to maxRetainedBlocks.
    ASSERT_NE(arena.Allocate(4000, 16), nullptr);
    ASSERT_NE(arena.Allocate(4000, 16), nullptr);
    ASSERT_NE(arena.Allocate(4000, 16), nullptr);
    EXPECT_GT(arena.PageCount(), 2u);

    arena.Reset();
    EXPECT_EQ(arena.BytesUsed(), 0u);
    EXPECT_EQ(arena.PageCount(), 2u);
}

TEST(FrameUploadArenaTest, PagedExpansionAlignmentAndIdleReclaim)
{
    FakeUploadPageAllocator allocator;
    FrameUploadArenaConfig  cfg;
    cfg.defaultPageBytes  = 4096;
    cfg.maxTotalBytes     = 16384;
    cfg.idleReclaimFrames = 3;

    FrameUploadArena arena(allocator, cfg);
    arena.BeginFrame(1);

    auto s1 = arena.Allocate(1000, 256);
    ASSERT_TRUE(std::holds_alternative<FrameUploadSlice>(s1));
    EXPECT_EQ(std::get<FrameUploadSlice>(s1).offset, 0u);

    auto s2 = arena.Allocate(1000, 256);
    ASSERT_TRUE(std::holds_alternative<FrameUploadSlice>(s2));
    EXPECT_EQ(std::get<FrameUploadSlice>(s2).offset, 1024u);

    // Push past first 4 KiB page to trigger expansion to a second page.
    auto s3 = arena.Allocate(3000, 256);
    ASSERT_TRUE(std::holds_alternative<FrameUploadSlice>(s3));
    EXPECT_EQ(arena.GetStats().totalPages, 2u);
    EXPECT_EQ(allocator.allocCalls, 2u);

    // Budget cap enforced cleanly.
    auto tooBig = arena.Allocate(32768, 256);
    ASSERT_TRUE(std::holds_alternative<FrameError>(tooBig));
    EXPECT_EQ(std::get<FrameError>(tooBig).code, FrameErrorCode::OUT_OF_MEMORY);

    // Advance 3 idle frames -> trailing second page is reclaimed while keeping warm page 0.
    arena.BeginFrame(2);
    EXPECT_EQ(arena.GetStats().totalPages, 2u);
    arena.BeginFrame(4);
    EXPECT_EQ(arena.GetStats().totalPages, 1u);
    EXPECT_EQ(arena.GetStats().pageReclaims, 1u);
    EXPECT_EQ(allocator.releaseCalls, 1u);
}

TEST(SerialRetirementQueueTest, StrictSerialOrderingAndLockFreeReclaimCallbacks)
{
    SerialRetirementQueue queue;
    std::vector<int>      order;

    queue.Enqueue(5, [&]() { order.push_back(50); });
    queue.Enqueue(2, [&]() {
        order.push_back(20);
        // Re-entrant enqueue during callback must not deadlock.
        queue.Enqueue(10, [&]() { order.push_back(100); });
    });
    queue.Enqueue(2, [&]() { order.push_back(21); });
    queue.Enqueue(8, [&]() { order.push_back(80); });

    EXPECT_EQ(queue.PendingCount(), 4u);
    EXPECT_EQ(queue.Reclaim(1), 0u);
    EXPECT_EQ(queue.Reclaim(2), 2u);
    EXPECT_EQ(order, (std::vector<int>{20, 21}));

    EXPECT_EQ(queue.Reclaim(5), 1u);
    EXPECT_EQ(order, (std::vector<int>{20, 21, 50}));

    EXPECT_EQ(queue.FlushAll(), 2u);
    EXPECT_EQ(order, (std::vector<int>{20, 21, 50, 80, 100}));
    EXPECT_EQ(queue.PendingCount(), 0u);
}

TEST(FrameTransientPoolCacheTest, CachesRequirementsAcrossFramesAndAllocatesWithoutHoldingLock)
{
    FakeTransientDevice device;
    FrameTransientPool  pool(device, FrameTransientPoolLimits{64, 64ull * 1024 * 1024, TransientAliasingMode::HEAP});

    // Two non-overlapping transient images with different formats trigger Layer 2 heap planning.
    FrameGraphData data;
    FrameGraphImage img0;
    img0.transient         = true;
    img0.final             = ImageLayout::GENERAL;
    img0.descriptor.format = PixelFormat::RGBA8_UNORM;
    img0.descriptor.extent = {64, 64, 1};
    img0.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET;
    img0.descriptor.memory = MemoryType::GPU_ONLY;
    data.images.push_back(img0);

    FrameGraphImage img1   = img0;
    img1.descriptor.format = PixelFormat::RGBA16_SFLOAT;
    data.images.push_back(img1);

    FrameGraphAnalysis analysis;
    analysis.usedImages     = {0, 1};
    analysis.imageLifetimes = {{0, 0}, {2, 2}};

    // Frame 1 (epoch 1): populates requirements cache.
    {
        auto res1 = pool.Acquire(data, analysis, 1);
        ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(res1));
    }
    const uint32_t queriesAfterFrame1 = device.imageReqCalls.load();
    EXPECT_EQ(queriesAfterFrame1, 2u);

    // Frame 2 (same epoch 1): steady-state hits cache with zero extra driver requirement queries.
    {
        auto res2 = pool.Acquire(data, analysis, 1);
        ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(res2));
    }
    EXPECT_EQ(device.imageReqCalls.load(), queriesAfterFrame1);
    EXPECT_GE(pool.GetStats().reqCacheHits, 2u);

    // Frame 3 (new epoch 2): epoch change invalidates cache cleanly.
    {
        auto res3 = pool.Acquire(data, analysis, 2);
        ASSERT_TRUE(std::holds_alternative<FrameResourceBindings>(res3));
    }
    EXPECT_EQ(device.imageReqCalls.load(), queriesAfterFrame1 + 2u);

    // Verify GetStats() does not block while CreateImage runs outside the pool mutex.
    pool.SetAliasingMode(TransientAliasingMode::OBJECT);
    device.pauseOnCreate = true;
    FrameGraphData single;
    FrameGraphImage img2   = img0;
    img2.descriptor.extent = {128, 128, 1};
    single.images.push_back(img2);
    FrameGraphAnalysis singleAnalysis;
    singleAnalysis.usedImages     = {0};
    singleAnalysis.imageLifetimes = {{0, 0}};

    std::atomic<bool> acquireDone{false};
    std::thread       worker([&]() {
        auto res = pool.Acquire(single, singleAnalysis, 2);
        EXPECT_TRUE(std::holds_alternative<FrameResourceBindings>(res));
        acquireDone.store(true);
    });

    {
        std::unique_lock lock(device.pauseMutex);
        device.pauseCv.wait(lock, [&]() { return device.enteredCreate; });
    }

    // Must return immediately while worker is paused inside device.CreateImage().
    const auto liveStats = pool.GetStats();
    EXPECT_EQ(liveStats.aliasingMode, TransientAliasingMode::OBJECT);
    EXPECT_FALSE(acquireDone.load());

    {
        std::lock_guard lock(device.pauseMutex);
        device.releaseCreate = true;
    }
    device.pauseCv.notify_all();
    worker.join();
    EXPECT_TRUE(acquireDone.load());
}

TEST(BindlessSlotTableTest, DisjointResourceSamplerSpacesGenerationalReuseAndCapacity)
{
    BindlessSlotTable emptyTable(0u, 0u);
    const auto        unsupported = emptyTable.Allocate(BindlessResourceKind::SAMPLED_IMAGE);
    ASSERT_TRUE(std::holds_alternative<FrameError>(unsupported));
    EXPECT_EQ(std::get<FrameError>(unsupported).code, FrameErrorCode::UNSUPPORTED);

    BindlessSlotTable table(2u, 1u);
    const auto        badKind = table.Allocate(BindlessResourceKind::END);
    ASSERT_TRUE(std::holds_alternative<FrameError>(badKind));
    EXPECT_EQ(std::get<FrameError>(badKind).code, FrameErrorCode::INVALID_ARGUMENT);

    const auto r0 = std::get<BindlessHandle>(table.Allocate(BindlessResourceKind::SAMPLED_IMAGE, 101u));
    const auto r1 = std::get<BindlessHandle>(table.Allocate(BindlessResourceKind::STORAGE_BUFFER, 102u));
    const auto s0 = std::get<BindlessHandle>(table.Allocate(BindlessResourceKind::SAMPLER, 201u));
    EXPECT_EQ(r0.index, 0u);
    EXPECT_EQ(r0.generation, 1u);
    EXPECT_EQ(r0.kind, BindlessResourceKind::SAMPLED_IMAGE);
    EXPECT_EQ(r1.index, 1u);
    EXPECT_EQ(s0.index, 0u);
    EXPECT_EQ(s0.kind, BindlessResourceKind::SAMPLER);
    EXPECT_EQ(table.LiveResourceCount(), 2u);
    EXPECT_EQ(table.LiveSamplerCount(), 1u);
    EXPECT_EQ(table.LiveTotalCount(), 3u);

    // Exhausted resource and sampler spaces return OUT_OF_MEMORY independently.
    const auto rOom = table.Allocate(BindlessResourceKind::STORAGE_IMAGE);
    ASSERT_TRUE(std::holds_alternative<FrameError>(rOom));
    EXPECT_EQ(std::get<FrameError>(rOom).code, FrameErrorCode::OUT_OF_MEMORY);
    const auto sOom = table.Allocate(BindlessResourceKind::SAMPLER);
    ASSERT_TRUE(std::holds_alternative<FrameError>(sOom));
    EXPECT_EQ(std::get<FrameError>(sOom).code, FrameErrorCode::OUT_OF_MEMORY);

    // Wrong kind or wrong generation is rejected without freeing the slot.
    auto wrongKind = r0;
    wrongKind.kind = BindlessResourceKind::STORAGE_BUFFER;
    EXPECT_TRUE(std::holds_alternative<FrameError>(table.Free(wrongKind)));

    uint64_t ownerTag = 0;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(table.Free(r0, &ownerTag)));
    EXPECT_EQ(ownerTag, 101u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(table.Free(r0)));

    // Reusing freed slot bumps generation.
    const auto r0Reused = std::get<BindlessHandle>(table.Allocate(BindlessResourceKind::UNIFORM_BUFFER, 103u));
    EXPECT_EQ(r0Reused.index, r0.index);
    EXPECT_EQ(r0Reused.generation, r0.generation + 1u);
    EXPECT_EQ(r0Reused.kind, BindlessResourceKind::UNIFORM_BUFFER);
}
