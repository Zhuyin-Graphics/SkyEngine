//
// Created on 2026/10/15.
//

#include "rdg/D3D12FrameCompiler.h"

#include "GpuTestSupport.h"
#include "graph/FrameGraphBuilder.h"
#include <D3D12Device.h>
#include <D3D12Image.h>
#include <algorithm>
#include <atomic>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindings.h>
#include <condition_variable>
#include <core/async/ThreadPool.h>
#include <core/util/DynamicModule.h>
#include <d3d12sdklayers.h>
#include <future>
#include <map>
#include <set>
#include <span>

namespace {
    struct DxProbe {
        enum class Fault { NONE, ALLOCATOR, LIST, RESET_ALLOCATOR, BEGIN, END, PIPELINE, COMPUTE_PIPELINE, TARGETS };
        struct List {
            std::thread::id owner;
            bool            recording = false;
            uint32_t        first     = UINT32_MAX;
        };
        explicit DxProbe(D3D12Device &device) : fn(const_cast<D3D12Functions &>(device.GetFunctions())), saved(fn)
        {
            active                    = this;
            fn.createAllocator        = CreateAllocator;
            fn.createList             = CreateList;
            fn.resetAllocator         = ResetAllocator;
            fn.resetList              = Begin;
            fn.closeList              = End;
            fn.draw                   = Draw;
            fn.execute                = Execute;
            fn.signal                 = Signal;
            fn.completed              = Completed;
            fn.createGraphicsPipeline = Pipeline;
            fn.createComputePipeline  = ComputePipeline;
            fn.createDescriptorHeap   = Targets;
        }
        ~DxProbe()
        {
            fn     = saved;
            active = nullptr;
        }
        bool Fail(Fault point)
        {
            return fault == point && !injected.exchange(true);
        }
        static HRESULT CreateAllocator(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator **out)
        {
            if (active->Fail(Fault::ALLOCATOR))
                return E_OUTOFMEMORY;
            const auto result = active->saved.createAllocator(device, type, out);
            if (SUCCEEDED(result)) {
                std::lock_guard lock(active->mutex);
                active->allocators[*out] = std::this_thread::get_id();
            }
            return result;
        }
        static HRESULT
        CreateList(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator *allocator, ID3D12GraphicsCommandList **out)
        {
            if (active->Fail(Fault::LIST))
                return E_OUTOFMEMORY;
            const auto result = active->saved.createList(device, type, allocator, out);
            if (SUCCEEDED(result)) {
                std::lock_guard lock(active->mutex);
                ++active->createdLists;
                active->lists[*out] = {};
            }
            return result;
        }
        static HRESULT ResetAllocator(ID3D12CommandAllocator *allocator)
        {
            {
                std::lock_guard lock(active->mutex);
                EXPECT_FALSE(active->protectedAllocators.contains(allocator));
                if (active->allocators.contains(allocator))
                    EXPECT_EQ(active->allocators[allocator], std::this_thread::get_id());
                ++active->resets;
            }
            return std::this_thread::get_id() != active->coordinator && active->Fail(Fault::RESET_ALLOCATOR)
                       ? E_OUTOFMEMORY
                       : active->saved.resetAllocator(allocator);
        }
        static HRESULT Begin(ID3D12GraphicsCommandList *list, ID3D12CommandAllocator *allocator)
        {
            if (active->Fail(Fault::BEGIN))
                return E_OUTOFMEMORY;
            const auto result = active->saved.resetList(list, allocator);
            if (FAILED(result))
                return result;
            std::unique_lock lock(active->mutex);
            auto            &entry = active->lists[list];
            EXPECT_FALSE(entry.recording);
            entry = {std::this_thread::get_id(), true, UINT32_MAX};
            ++active->concurrent;
            active->maximum = std::max(active->maximum, active->concurrent);
            active->threads.insert(entry.owner);
            ++active->begun;
            active->cv.notify_all();
            if (active->gateBegins && active->begun <= 2)
                EXPECT_TRUE(active->cv.wait_for(lock, 5s, [] { return active->begun >= 2 || active->released; }));
            return result;
        }
        static void Draw(ID3D12GraphicsCommandList *list, UINT vertices, UINT instances, UINT firstVertex, UINT firstInstance)
        {
            {
                std::unique_lock lock(active->mutex);
                auto            &entry = active->lists[list];
                EXPECT_TRUE(entry.recording);
                EXPECT_EQ(entry.owner, std::this_thread::get_id());
                if (entry.first == UINT32_MAX)
                    entry.first = firstInstance;
                if (active->delayFirst && firstInstance == 0)
                    EXPECT_TRUE(active->cv.wait_for(lock, 5s, [] { return active->finished > 0 || active->released; }));
            }
            active->saved.draw(list, vertices, instances, firstVertex, firstInstance);
        }
        static HRESULT End(ID3D12GraphicsCommandList *list)
        {
            std::unique_lock lock(active->mutex);
            auto            &entry = active->lists[list];
            if (!entry.recording)
                return active->saved.closeList(list);
            EXPECT_EQ(entry.owner, std::this_thread::get_id());
            if (active->holdEnd && entry.first != 0) {
                ++active->held;
                active->cv.notify_all();
                EXPECT_TRUE(active->cv.wait_for(lock, 5s, [] { return active->released; }));
            }
            HRESULT failure = S_OK;
            if (active->endFailures.contains(entry.first))
                failure = active->endFailures[entry.first];
            else if (active->Fail(Fault::END))
                failure = E_OUTOFMEMORY;
            entry.recording = false;
            --active->concurrent;
            ++active->finished;
            active->finishOrder.push_back(entry.first);
            active->cv.notify_all();
            lock.unlock();
            return FAILED(failure) ? failure : active->saved.closeList(list);
        }
        static void Execute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists)
        {
            std::lock_guard lock(active->mutex);
            EXPECT_EQ(active->concurrent, 0u);
            EXPECT_EQ(std::this_thread::get_id(), active->coordinator);
            ++active->submits;
            active->order.clear();
            for (UINT i = 0; i < count; ++i)
                active->order.push_back(active->lists[static_cast<ID3D12GraphicsCommandList *>(lists[i])].first);
            active->saved.execute(queue, count, lists);
        }
        static HRESULT Signal(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value)
        {
            std::unique_lock lock(active->mutex);
            if (active->holdIdle) {
                EXPECT_EQ(active->concurrent, 0u);
                active->idleEntered = true;
                active->cv.notify_all();
                EXPECT_TRUE(active->cv.wait_for(lock, 5s, [] { return active->releaseIdle; }));
            }
            if (active->failSignal) {
                active->failSignal = false;
                return E_OUTOFMEMORY;
            }
            return active->saved.signal(queue, fence, value);
        }
        static UINT64 Completed(ID3D12Fence *fence)
        {
            return active->queryOverride ? active->queryValue : active->saved.completed(fence);
        }
        static HRESULT Pipeline(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, ID3D12PipelineState **out)
        {
            ++active->graphicsPipelines;
            return active->Fail(Fault::PIPELINE) ? active->compileFailure : active->saved.createGraphicsPipeline(device, desc, out);
        }
        static HRESULT ComputePipeline(ID3D12Device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, ID3D12PipelineState **out)
        {
            ++active->computePipelines;
            return active->Fail(Fault::COMPUTE_PIPELINE) ? active->compileFailure : active->saved.createComputePipeline(device, desc, out);
        }
        static HRESULT Targets(ID3D12Device *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc, ID3D12DescriptorHeap **out)
        {
            return active->Fail(Fault::TARGETS) ? active->compileFailure : active->saved.createDescriptorHeap(device, desc, out);
        }
        void Release()
        {
            std::lock_guard lock(mutex);
            released = true;
            cv.notify_all();
        }
        D3D12Functions                                     &fn;
        D3D12Functions                                      saved;
        static inline DxProbe                              *active      = nullptr;
        const std::thread::id                               coordinator = std::this_thread::get_id();
        std::mutex                                          mutex;
        std::condition_variable                             cv;
        std::map<ID3D12GraphicsCommandList *, List>         lists;
        std::map<ID3D12CommandAllocator *, std::thread::id> allocators;
        std::set<ID3D12CommandAllocator *>                  protectedAllocators;
        std::set<std::thread::id>                           threads;
        std::map<uint32_t, HRESULT>                         endFailures;
        std::vector<uint32_t>                               finishOrder, order;
        Fault                                               fault          = Fault::NONE;
        HRESULT                                             compileFailure = E_OUTOFMEMORY;
        std::atomic_bool                                    injected{false};
        uint32_t concurrent = 0, maximum = 0, begun = 0, finished = 0, held = 0, submits = 0, createdLists = 0, resets = 0;
        uint32_t                                            graphicsPipelines = 0, computePipelines = 0;
        bool     gateBegins = false, delayFirst = false, holdEnd = false, released = false;
        bool     failSignal = false, queryOverride = false, holdIdle = false, idleEntered = false, releaseIdle = false;
        UINT64   queryValue = 0;
    };

    class D3D12CustomComputeEncoder final : public FrameCustomPassEncoder {
    public:
        Device                                        *device = nullptr;
        ShaderPtr                                      shader;
        CounterPtr<ComputePipeline>                    pipeline;
        mutable std::mutex                             mutex;
        mutable std::vector<CounterPtr<ResourceGroup>> retainedGroups;
        FrameOperationResult                           Encode(FrameCustomPassContext &context) const noexcept override
        {
            if (!device || !shader || !pipeline || context.buffers.empty())
                return FrameError{FrameErrorCode::INVALID_STATE, "Custom compute context incomplete"};
            CounterPtr<ResourceGroup> group(device->CreateResourceGroup({shader.Get(), 0}));
            if (!group)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Custom compute group allocation failed"};
            auto descriptor = group->CreateEncoder();
            if (!descriptor || !descriptor->WriteBuffer(0, context.buffers[0], 0, 64, 0) || !descriptor->End())
                return FrameError{FrameErrorCode::ENCODE_FAILED, "Custom compute descriptor encoding failed"};
            auto encoder = context.command.CreateComputeEncoder();
            encoder->BindPipeline(pipeline.Get());
            encoder->BindResourceGroup(0, group.Get());
            encoder->Dispatch(4, 1, 1);
            std::lock_guard lock(mutex);
            retainedGroups.push_back(std::move(group));
            return FrameOperationComplete{};
        }
    };
    class D3D12FrameCompilerTest : public testing::Test {
    protected:
        void SetUp() override
        {
            device = static_cast<D3D12Device *>(gputest::AcquireSharedDevice(API::DX12, true));
            ASSERT_TRUE(device);
            ASSERT_TRUE(SUCCEEDED(device->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&debug))));
            debug->ClearStoredMessages();
            ResetContext(2);
        }
        void TearDown() override
        {
            context.reset();
            pool.reset();
            debug.Reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        void ResetContext(uint32_t workers, uint32_t slots = 2, uint32_t budget = 32, uint32_t renderTargets = 256, bool gpuProfiling = false)
        {
            context.reset();
            pool = workers > 1 ? std::make_unique<ThreadPool>(workers) : nullptr;
            RenderBackendInit info{};
            info.inflightFrames       = slots;
            info.maxRecordingsPerSlot = budget;
            info.renderTargets        = renderTargets;
            info.gpuProfiling         = gpuProfiling;
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
        }
        ShaderHandle ShaderOf(bool green = false)
        {
            return CompileGpuGraphicsShader(*context, kGpuFullscreenSource, "VSMain", green ? "Green" : "Red");
        }
        FrameGraphImage ImageOf()
        {
            FrameGraphImage image;
            image.descriptor.format = PixelFormat::RGBA8_UNORM;
            image.descriptor.extent = {8, 8, 1};
            image.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
            image.image             = CreateBackendImage(*context, image.descriptor);
            return image;
        }
        BufferHandle BufferOf(bool upload, uint64_t size = 256)
        {
            return CreateBackendBuffer(*context, size, upload ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::TRANSFER_DST,
                                       upload ? MemoryType::CPU_TO_GPU : MemoryType::GPU_TO_CPU);
        }
        struct CopyPatch {
            BufferImageCopy region;
            uint8_t         seed = 0;
        };
        struct CopyRoundTrip {
            std::shared_ptr<const FrozenFrameGraph> graph;
            BufferHandle                            readback;
            uint64_t                                readbackSize = 0;
            std::vector<uint8_t>                    expected;
        };
        static BufferImageCopy CopyRegion(
            uint32_t width, uint32_t height, uint64_t offset, uint32_t pitch, uint32_t level = 0, uint32_t layer = 0, int32_t x = 0, int32_t y = 0)
        {
            BufferImageCopy region{};
            region.bufferOffset       = offset;
            region.bufferRowLength    = pitch / 4;
            region.subRange.level     = level;
            region.subRange.baseLayer = layer;
            region.subRange.layers    = 1;
            region.imageOffset        = {x, y, 0};
            region.imageExtent        = {width, height, 1};
            return region;
        }
        void BuildCopyRoundTrip(CopyRoundTrip                   &result,
                                Image::Descriptor                descriptor,
                                std::span<const CopyPatch>       uploads,
                                std::span<const BufferImageCopy> reads)
        {
            const auto end = [](const BufferImageCopy &region) {
                return region.bufferOffset + uint64_t{region.imageExtent.height - 1} * region.bufferRowLength * 4 +
                       uint64_t{region.imageExtent.width} * 4;
            };
            uint64_t sourceBytes = 0, targetBytes = 0;
            for (const auto &patch : uploads)
                sourceBytes = std::max(sourceBytes, end(patch.region));
            for (const auto &region : reads)
                targetBytes = std::max(targetBytes, end(region));
            sourceBytes += 64;
            targetBytes += 64;
            const auto source   = BufferOf(true, sourceBytes);
            const auto guards   = BufferOf(true, targetBytes);
            result.readback     = BufferOf(false, targetBytes);
            result.readbackSize = targetBytes;
            ASSERT_TRUE(source.IsValid());
            ASSERT_TRUE(guards.IsValid());
            ASSERT_TRUE(result.readback.IsValid());
            std::vector<uint8_t> sourceData(sourceBytes, uint8_t{0xA5});
            std::vector<std::vector<uint8_t>> imageBytes(descriptor.mipLevels * descriptor.arrayLayers);
            for (uint32_t layer = 0; layer < descriptor.arrayLayers; ++layer)
                for (uint32_t level = 0; level < descriptor.mipLevels; ++level)
                    imageBytes[layer * descriptor.mipLevels + level].resize(uint64_t{std::max(1u, descriptor.extent.width >> level)} *
                                                                            std::max(1u, descriptor.extent.height >> level) * 4);
            for (const auto &patch : uploads) {
                const auto    &region = patch.region;
                const uint32_t width  = std::max(1u, descriptor.extent.width >> region.subRange.level);
                auto          &pixels = imageBytes[region.subRange.baseLayer * descriptor.mipLevels + region.subRange.level];
                for (uint32_t y = 0; y < region.imageExtent.height; ++y)
                    for (uint32_t x = 0; x < region.imageExtent.width; ++x)
                        for (uint32_t channel = 0; channel < 4; ++channel) {
                            const auto value = static_cast<uint8_t>((patch.seed + x * 13 + y * 37 + channel * 61) % 251);
                            sourceData[region.bufferOffset + uint64_t{y} * region.bufferRowLength * 4 + x * 4 + channel]  = value;
                            pixels[(uint64_t{y + region.imageOffset.y} * width + x + region.imageOffset.x) * 4 + channel] = value;
                        }
            }
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, std::as_bytes(std::span{sourceData}))));
            std::vector<uint8_t> guardData(targetBytes, uint8_t{0xCD});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(guards, 0, std::as_bytes(std::span{guardData}))));
            result.expected.assign(targetBytes, 0xCD);
            for (const auto &region : reads) {
                const uint32_t width  = std::max(1u, descriptor.extent.width >> region.subRange.level);
                const auto    &pixels = imageBytes[region.subRange.baseLayer * descriptor.mipLevels + region.subRange.level];
                for (uint32_t y = 0; y < region.imageExtent.height; ++y)
                    std::copy_n(pixels.data() + (uint64_t{y + region.imageOffset.y} * width + region.imageOffset.x) * 4, region.imageExtent.width * 4,
                                result.expected.data() + region.bufferOffset + uint64_t{y} * region.bufferRowLength * 4);
            }
            descriptor.format = PixelFormat::RGBA8_UNORM;
            descriptor.usage  = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
            FrameGraphImage image;
            image.descriptor = descriptor;
            image.image      = CreateBackendImage(*context, descriptor);
            ASSERT_TRUE(image.image.IsValid());
            FrameGraphBuilder builder;
            const auto        imageHandle = std::get<GraphImageHandle>(builder.Import(image));
            const auto        from =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, source, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            const auto guardHandle =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, guards, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            const auto target = std::get<GraphBufferHandle>(
                ImportBackendBuffer(builder, *context, result.readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{guardHandle, target, 0, 0, targetBytes})));
            for (const auto &patch : uploads)
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    builder.Copy(BufferImageCopyPass{from, imageHandle, patch.region, ImageCopyDirection::BUFFER_TO_IMAGE})));
            for (const auto &region : reads)
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    builder.Copy(BufferImageCopyPass{target, imageHandle, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, targetBytes})));
            auto frozen = builder.Freeze();
            if (const auto *error = std::get_if<FrameError>(&frozen))
                FAIL() << error->message;
            result.graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(std::move(frozen));
        }
        static void ExpectCopyBytes(const CopyRoundTrip &result, const std::vector<uint8_t> &bytes)
        {
            ASSERT_EQ(bytes.size(), result.expected.size());
            const auto mismatch = std::mismatch(result.expected.begin(), result.expected.end(), bytes.begin());
            if (mismatch.first != result.expected.end())
                ADD_FAILURE() << "Byte " << std::distance(result.expected.begin(), mismatch.first) << ": expected " << uint32_t{*mismatch.first}
                              << ", got " << uint32_t{*mismatch.second};
        }
        static std::vector<const D3D12ImageCopyStep *> ImageCopies(const D3D12CompiledFrame &frame)
        {
            std::vector<const D3D12ImageCopyStep *> copies;
            for (const auto &task : frame.encoder->tasks)
                if (const auto *copy = std::get_if<D3D12ImageCopyStep>(&task.operation))
                    copies.push_back(copy);
            return copies;
        }
        BufferHandle StorageBufferOf()
        {
            return CreateBackendBuffer(*context, 64, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY);
        }
        ShaderHandle ComputeShaderOf(bool accumulate = false)
        {
            return CompileGpuComputeShader(*context, kGpuComputeSource, accumulate ? "Accumulate" : "CSMain");
        }
        FrameGraphImage StorageImageOf()
        {
            FrameGraphImage image;
            image.descriptor.format = PixelFormat::RGBA8_UNORM;
            image.descriptor.extent = {8, 8, 1};
            image.descriptor.usage  = ImageUsageFlagBit::STORAGE | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_SRC;
            image.image             = CreateBackendImage(*context, image.descriptor);
            return image;
        }
        ShaderHandle ComputeImageShaderOf()
        {
            return CompileGpuComputeShader(*context, kGpuComputeImageSource, "CSMain");
        }
        ShaderHandle SampleShaderOf()
        {
            return CompileGpuGraphicsShader(*context, kGpuSampleSource, "VSMain", "PSMain");
        }
        BufferHandle Readback(FrameGraphBuilder &builder, GraphImageHandle image)
        {
            auto       buffer = BufferOf(false);
            const auto target =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, buffer, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            BufferImageCopy region{};
            region.subRange.layers = 1;
            region.imageExtent     = {8, 8, 1};
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
                builder.Copy(BufferImageCopyPass{target, image, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 256})));
            return buffer;
        }
        std::pair<std::shared_ptr<const FrozenFrameGraph>, BufferHandle> Graph(bool fragmented = true)
        {
            FrameGraphBuilder builder;
            const auto        image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
            const auto        red = ShaderOf(), green = ShaderOf(true);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
            FrameRasterPass pass;
            pass.color           = image;
            const uint32_t count = fragmented ? 65 : 1;
            for (uint32_t i = 0; i < count; ++i)
                pass.draws.push_back({i + 1 == count ? green : red, {}, {3, 1, 0, i}, {}});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
            if (fragmented) {
                for (uint32_t i = 65; i < 70; ++i) {
                    FrameRasterPass next;
                    next.color = image;
                    next.load  = LoadOp::LOAD;
                    next.draws.push_back({i == 69 ? red : green, {}, {3, 1, 0, i}, {{4, 0}, {4, 8}}});
                    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(next))));
                }
            }
            auto buffer = Readback(builder, image);
            return {std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), buffer};
        }
        BackendFrameSlot Begin()
        {
            auto result = context->BeginFrameSlot();
            EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(result));
            return std::holds_alternative<BackendFrameSlot>(result) ? std::get<BackendFrameSlot>(result) : BackendFrameSlot{};
        }
        EncodingTicket Dispatch(std::shared_ptr<const FrozenFrameGraph> graph)
        {
            auto compiled = context->CompileFrame(Begin(), std::move(graph));
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
                return {};
            auto plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto result = context->DispatchEncode(plan, pool.get());
            EXPECT_FALSE(plan);
            EXPECT_TRUE(std::holds_alternative<EncodingTicket>(result));
            return std::holds_alternative<EncodingTicket>(result) ? std::get<EncodingTicket>(result) : EncodingTicket{};
        }
        FrameCollectResult Collect(const EncodingTicket &ticket)
        {
            const auto start    = std::chrono::steady_clock::now();
            const auto deadline = start + 5s;
            auto       result   = context->TryCollectEncode(ticket);
            while (std::holds_alternative<FramePending>(result) && std::chrono::steady_clock::now() < deadline) {
                gputest::PollWait(start);
                result = context->TryCollectEncode(ticket);
            }
            return result;
        }
        void Complete(size_t count = 1)
        {
            const auto start     = std::chrono::steady_clock::now();
            const auto deadline  = start + 5s;
            size_t     completed = 0;
            while (completed < count && std::chrono::steady_clock::now() < deadline) {
                std::array<FrameCompletion, 2> output;
                const auto                     received = context->PollCompletedFrames(output);
                for (size_t i = 0; i < received; ++i)
                    EXPECT_EQ(output[i].status, FrameCompletionStatus::COMPLETE);
                completed += received;
                if (!received)
                    gputest::PollWait(start);
            }
            EXPECT_EQ(completed, count);
        }
        std::vector<CompletedReadback> Execute(std::shared_ptr<const FrozenFrameGraph>                    graph,
                                               const std::function<void(const D3D12CompiledFrame &)>     &inspect   = {},
                                               std::span<const ReadbackRequest>                           readbacks = {})
        {
            auto compiled = context->CompileFrame(Begin(), std::move(graph));
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
                << (std::holds_alternative<FrameError>(compiled) ? std::get<FrameError>(compiled).message : "");
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
                return {};
            auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            if (inspect)
                inspect(*static_cast<const D3D12CompiledFrame *>(plan.get()));
            auto dispatched = context->DispatchEncode(plan, pool.get());
            EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
            if (!std::holds_alternative<EncodingTicket>(dispatched))
                return {};
            auto result = Collect(std::get<EncodingTicket>(dispatched));
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(result));
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(result))
                return {};
            auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(result));
            EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, readbacks)));
            Complete();
            return context->ConsumeCompletedReadbacks();
        }
        static std::vector<uint8_t> ExtractReadback(const std::vector<CompletedReadback> &readbacks, uint64_t requestId = 1)
        {
            for (const auto &item : readbacks) {
                if (item.requestId == requestId) {
                    EXPECT_TRUE(item.succeeded) << item.error.message;
                    return item.payload;
                }
            }
            ADD_FAILURE() << "Missing completed readback requestId=" << requestId;
            return {};
        }
        D3D12Device                    *device = nullptr;
        std::unique_ptr<ThreadPool>     pool;
        std::unique_ptr<IRenderBackend> context;
        ComPtr<ID3D12InfoQueue>         debug;
    };
} // namespace

TEST_F(D3D12FrameCompilerTest, FullscreenGeneratedTriangleReadsBackThroughOwnCompiler)
{
    FrameGraphBuilder builder;
    auto              image  = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    const auto        shader = ShaderOf();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    FrameRasterPass pass;
    pass.color = image;
    pass.draws.push_back({shader, {}, {3, 1, 0, 0}, {}});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Fullscreen(std::move(pass))));
    auto       readback = Readback(builder, image);
    const auto req      = MakeBufferReadback(readback, 256);
    const auto rbs      = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, std::span{&req, 1});
    const auto pixels   = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 255);
        EXPECT_EQ(pixels[i * 4 + 1], 0);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_F(D3D12FrameCompilerTest, IndirectCommandSignaturesRemainAliveAfterCacheEviction)
{
    constexpr uint32_t                            signatureCount = 130;
    std::array<CmdDrawLinear, signatureCount + 1> commands;
    commands.fill({3, 1, 0, 5});
    auto arguments = CreateBackendBuffer(*context, sizeof(commands), BufferUsageFlagBit::INDIRECT, MemoryType::CPU_TO_GPU);
    ASSERT_TRUE(arguments.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(arguments, 0, std::as_bytes(std::span{commands}))));
    FrameGraphBuilder builder;
    const auto        image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    const auto        argumentHandle =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, arguments, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
    const auto shader = ShaderOf();
    ASSERT_TRUE(shader.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    FrameRasterPass pass;
    pass.color = image;
    for (uint32_t i = 1; i <= signatureCount; ++i) {
        RasterDraw draw;
        draw.shader   = shader;
        draw.indirect = RasterIndirectDraw{{argumentHandle, 0, sizeof(commands)}, 2, i * static_cast<uint32_t>(sizeof(CmdDrawLinear))};
        pass.draws.push_back(std::move(draw));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    auto       readback = Readback(builder, image);
    const auto req      = MakeBufferReadback(readback, 256);
    const auto rbs      = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, std::span{&req, 1});
    const auto pixels   = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 255);
        EXPECT_EQ(pixels[i * 4 + 1], 0);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_F(D3D12FrameCompilerTest, InvalidDirectIndirectCommandRejectsSubmission)
{
    std::unique_ptr<CommandPool> pool(device->CreateCommandPool(QueueType::GRAPHICS));
    ASSERT_TRUE(pool);
    auto *command = pool->Allocate();
    ASSERT_TRUE(command);
    command->Begin();
    auto encoder = command->CreateComputeEncoder();
    ASSERT_TRUE(encoder);
    encoder->DispatchIndirect(nullptr, 0);
    encoder.reset();
    command->End();
    SubmitInfo info;
    info.commandBuffers.push_back(command);
    const auto result = device->GetQueue(QueueType::GRAPHICS)->TrySubmit(info);
    EXPECT_EQ(result.status, QueueSubmitStatus::REJECTED);
    EXPECT_EQ(result.error.nativeCode, E_INVALIDARG);
}

TEST_F(D3D12FrameCompilerTest, DirectAndIndirectComputeStorageBufferWritesReadBack)
{
    for (const bool indirect : {false, true}) {
        SCOPED_TRACE(indirect ? "indirect" : "direct");
        FrameGraphBuilder builder;
        auto              storage = StorageBufferOf();
        const auto        source =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, storage, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        auto       readback = BufferOf(false);
        const auto target =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto computeShader = ComputeShaderOf();
        ASSERT_TRUE(computeShader.IsValid());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
        FrameComputePass    compute;
        ComputeBindingDraft computeBindings;
        compute.shader   = computeShader;
        compute.dispatch = CmdDispatch{4, 1, 1};
        if (indirect) {
            const CmdDispatch dispatch{4, 1, 1};
            const auto        upload = CreateBackendBuffer(*context, sizeof(dispatch), BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
            ASSERT_TRUE(upload.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, std::as_bytes(std::span{&dispatch, 1}))));
            const auto argumentBuffer =
                CreateBackendBuffer(*context, sizeof(dispatch), BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::INDIRECT, MemoryType::GPU_ONLY);
            ASSERT_TRUE(argumentBuffer.IsValid());
            const auto from =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            const auto to =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, argumentBuffer, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{from, to, 0, 0, sizeof(dispatch)})));
            compute.dispatch = ComputeIndirectDispatch{{to, 0, sizeof(dispatch)}};
        }
        computeBindings.buffers.push_back({0, 0, {source, 0, 64}, 0, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{source, target, 0, 0, 64})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 64})));
        const auto req    = MakeBufferReadback(readback, 64);
        const auto rbs    = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, std::span{&req, 1});
        const auto bytes  = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 64u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], i + 7);
    }
}

TEST_F(D3D12FrameCompilerTest, ComputeStorageImageIsSampledByRaster)
{
    FrameGraphBuilder   builder;
    const auto          source        = std::get<GraphImageHandle>(builder.Import(StorageImageOf()));
    const auto          output        = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    const auto          computeShader = ComputeImageShaderOf();
    const auto          sampleShader  = SampleShaderOf();
    const auto          sampler       = CreateBackendSampler(*context);
    ASSERT_TRUE(computeShader.IsValid() && sampleShader.IsValid() && sampler.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, sampleShader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphSampler(builder, *context, sampler)));
    FrameComputePass    compute;
    ComputeBindingDraft computeBindings;
    compute.shader   = computeShader;
    compute.dispatch = CmdDispatch{8, 8, 1};
    computeBindings.images.push_back({0, 0, source, {}, FrameAccessMode::WRITE});
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
    FrameRasterPass raster;
    raster.color = output;
    RasterDraw         draw;
    RasterBindingDraft drawBindings;
    draw.shader  = sampleShader;
    draw.command = {3, 1, 0, 0};
    drawBindings.images.push_back({0, 0, source, {}});
    drawBindings.samplers.push_back({0, 1, sampler});
    const auto refl = context->GetShaderReflection(sampleShader);
    ASSERT_TRUE(refl);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(drawBindings))));
    raster.draws.push_back(std::move(draw));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
    auto       readback = Readback(builder, output);
    const auto req      = MakeBufferReadback(readback, 256);
    const auto rbs      = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, std::span{&req, 1});
    const auto pixels   = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 0);
        EXPECT_EQ(pixels[i * 4 + 1], 255);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_F(D3D12FrameCompilerTest, SharedImageCombinesVertexAndFragmentReadStates)
{
    constexpr const char *source = R"(
[AuroraResource(0,0,"fixture/stage-sample")] [[vk::binding(0,0)]] Texture2D<float4> vertexImage : register(t0);
[AuroraResource(0,1,"fixture/stage-sample")] [[vk::binding(1,0)]] Texture2D<float4> fragmentImage : register(t1);
struct Varying { float4 position : SV_Position; float4 value : COLOR; };
Varying VSMain(uint i : SV_VertexID) {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    Varying output;
    output.position = float4(positions[i], 0, 1);
    output.value = vertexImage.Load(int3(0,0,0));
    return output;
}
float4 PSMain(Varying input) : SV_Target { return (input.value + fragmentImage.Load(int3(0,0,0))) * 0.5; }
)";
    const auto shader        = CompileGpuGraphicsShader(*context, source, "VSMain", "PSMain");
    const auto computeShader = ComputeImageShaderOf();
    ASSERT_TRUE(shader.IsValid() && computeShader.IsValid());

    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
    auto input = StorageImageOf();
    ASSERT_TRUE(input.image.IsValid());
    const auto       sampled = std::get<GraphImageHandle>(builder.Import(std::move(input)));
    const auto       output  = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    FrameComputePass compute;
    compute.shader   = computeShader;
    compute.dispatch = CmdDispatch{8, 8, 1};
    ComputeBindingDraft computeBindings;
    computeBindings.images.push_back({0, 0, sampled, {}, FrameAccessMode::WRITE});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));

    FrameRasterPass raster;
    raster.color = output;
    RasterDraw draw;
    draw.shader  = shader;
    draw.command = {3, 1, 0, 0};
    RasterBindingDraft bindings;
    bindings.images.push_back({0, 0, sampled, {}});
    bindings.images.push_back({0, 1, sampled, {}});
    const auto refl = context->GetShaderReflection(shader);
    ASSERT_TRUE(refl);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(bindings))));
    raster.draws.push_back(std::move(draw));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
    auto       readback = Readback(builder, output);
    const auto req      = MakeBufferReadback(readback, 256);
    const auto rbs      = Execute(
        std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()),
        [&](const D3D12CompiledFrame &plan) {
            ASSERT_LT(sampled.index, plan.resources.images.size());
            const auto *native = static_cast<D3D12Image *>(plan.resources.images[sampled.index].Get())->GetNativeHandle();
            uint32_t    transitions = 0;
            for (const auto &task : plan.encoder->tasks) {
                if (!std::holds_alternative<D3D12RasterFragment>(task.operation))
                    continue;
                for (const auto &barrier : task.before) {
                    if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || barrier.Transition.pResource != native)
                        continue;
                    ++transitions;
                    EXPECT_EQ(barrier.Transition.Subresource, 0u);
                    EXPECT_EQ(barrier.Transition.StateBefore, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    EXPECT_EQ(barrier.Transition.StateAfter, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
            }
            EXPECT_EQ(transitions, 1u);
        },
        std::span{&req, 1});
    const auto pixels = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 0);
        EXPECT_EQ(pixels[i * 4 + 1], 255);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_F(D3D12FrameCompilerTest, ComputePipelineCacheReusesAcrossCompilesAndRetainsEvictedPlans)
{
    const auto shader = CompileGpuComputeShader(*context, kGpuComputeUniformSource, "CSMain", ComputeUniformPolicies(false));
    ASSERT_TRUE(shader.IsValid());
    auto [graph, readback] = RepeatedComputeUniformGraph(*context, shader, false, false);
    ASSERT_TRUE(graph);
    ASSERT_TRUE(readback.IsValid());
    DxProbe                          probe(*device);
    CounterPtr<D3D12ComputePipeline> first;
    for (uint32_t iteration = 0; iteration < 3; ++iteration) {
        const auto req = MakeBufferReadback(readback, 16);
        const auto rbs = Execute(
            graph,
            [&](const D3D12CompiledFrame &plan) {
                uint32_t dispatches = 0;
                for (const auto &task : plan.encoder->tasks) {
                    const auto *step = std::get_if<D3D12ComputeStep>(&task.operation);
                    if (!step)
                        continue;
                    ++dispatches;
                    if (!first && iteration == 0)
                        first = step->pipeline;
                    if (iteration < 2)
                        EXPECT_EQ(step->pipeline.Get(), first.Get());
                }
                EXPECT_EQ(dispatches, 2u);
                EXPECT_EQ(probe.computePipelines, iteration < 2 ? 1u : 2u);
                if (iteration == 1) {
                    first.Reset(nullptr);
                    device->GetFrameComputePipelineCache().Clear();
                }
            },
            std::span{&req, 1});
        const auto bytes = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 16u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], 81u + i);
    }
}

TEST_F(D3D12FrameCompilerTest, GpuProducedStorageCombinesVertexAndShaderReadSynchronization)
{
    for (const bool computeProducer : {false, true}) {
        auto [graph, readback] = RasterStorageGraph(*context, computeProducer);
        ASSERT_TRUE(graph);
        ASSERT_TRUE(readback.IsValid());
        const auto req = MakeBufferReadback(readback, 256);
        const auto rbs = Execute(
            graph,
            [&](const D3D12CompiledFrame &plan) {
                uint32_t combined = 0;
                for (const auto &task : plan.encoder->tasks) {
                    if (!std::holds_alternative<D3D12RasterFragment>(task.operation))
                        continue;
                    const auto state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    for (const auto &barrier : task.before)
                        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barrier.Transition.StateAfter == state) {
                            ++combined;
                            EXPECT_EQ(barrier.Transition.StateBefore,
                                      computeProducer ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST);
                        }
                }
                EXPECT_EQ(combined, 1u);
            },
            std::span{&req, 1});
        const auto pixels = ExtractReadback(rbs);
        ASSERT_EQ(pixels.size(), 256u);
        for (uint32_t i = 0; i < 64; ++i) {
            EXPECT_EQ(pixels[i * 4], 0);
            EXPECT_EQ(pixels[i * 4 + 1], 255);
            EXPECT_EQ(pixels[i * 4 + 2], 0);
            EXPECT_EQ(pixels[i * 4 + 3], 255);
        }
    }
}

TEST_F(D3D12FrameCompilerTest, BindingGroupsReuseTablesWhileDynamicOffsetsAndBaseRangesStayIndependent)
{
    for (uint32_t scenario = 0; scenario < 3; ++scenario) {
        const bool dynamic      = scenario == 1;
        const bool changedRange = scenario == 2;
        const auto shader       = CompileGpuComputeShader(*context, kGpuComputeUniformSource, "CSMain", ComputeUniformPolicies(dynamic));
        ASSERT_TRUE(shader.IsValid());
        auto [graph, readback] = RepeatedComputeUniformGraph(*context, shader, dynamic, changedRange);
        ASSERT_TRUE(graph);
        ASSERT_TRUE(readback.IsValid());
        const auto req = MakeBufferReadback(readback, 16);
        const auto rbs = Execute(
            graph,
            [&](const D3D12CompiledFrame &plan) {
                std::vector<const D3D12ComputeStep *> steps;
                for (const auto &task : plan.encoder->tasks)
                    if (const auto *compute = std::get_if<D3D12ComputeStep>(&task.operation))
                        steps.push_back(compute);
                ASSERT_EQ(steps.size(), 2u);
                ASSERT_EQ(steps[0]->tables.size(), dynamic ? 1u : 2u);
                ASSERT_EQ(steps[1]->tables.size(), steps[0]->tables.size());
                EXPECT_EQ(steps[0]->tables.back().descriptor.ptr, steps[1]->tables.back().descriptor.ptr);
                if (changedRange)
                    EXPECT_NE(steps[0]->tables.front().descriptor.ptr, steps[1]->tables.front().descriptor.ptr);
                else
                    EXPECT_EQ(steps[0]->tables.front().descriptor.ptr, steps[1]->tables.front().descriptor.ptr);
                if (dynamic) {
                    ASSERT_EQ(steps[0]->uniforms.size(), 2u);
                    ASSERT_EQ(steps[1]->uniforms.size(), 2u);
                    for (uint32_t i = 0; i < 2; ++i) {
                        EXPECT_EQ(steps[0]->uniforms[i].root, steps[1]->uniforms[i].root);
                        EXPECT_NE(steps[0]->uniforms[i].address, steps[1]->uniforms[i].address);
                    }
                }
            },
            std::span{&req, 1});
        const auto bytes = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 16u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], (dynamic || changedRange ? 117u : 81u) + i);
    }
}

TEST_F(D3D12FrameCompilerTest, CustomReadsStorageImageAndBuffer)
{
    const auto function = CompileGpuFunction(*device, kGpuStorageReadSource, ShaderStageFlagBit::CS, "CSMain");
    ASSERT_TRUE(function);
    Shader::Descriptor desc{};
    desc.cs           = function.Get();
    const auto shader = ShaderPtr(device->CreateShader(desc));
    ASSERT_TRUE(shader);
    auto [graph, readback] = CustomStorageReadGraph(*device, *context, ComputeImageShaderOf(), ComputeShaderOf(), shader);
    ASSERT_TRUE(graph);
    const auto req   = MakeBufferReadback(readback, 16);
    const auto rbs   = Execute(graph, {}, std::span{&req, 1});
    const auto bytes = ExtractReadback(rbs);
    ASSERT_EQ(bytes.size(), 16u);
    uint32_t values[4]{};
    std::memcpy(values, bytes.data(), sizeof(values));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(values[i], 262u + i);
}

TEST_F(D3D12FrameCompilerTest, CustomComputeWritesDeclaredBufferReadBack)
{
    const auto cs = CompileGpuFunction(*device, kGpuComputeSource, ShaderStageFlagBit::CS, "CSMain");
    ASSERT_TRUE(cs);
    Shader::Descriptor shaderDesc{};
    shaderDesc.cs = cs.Get();
    ShaderPtr shader(device->CreateShader(shaderDesc));
    ASSERT_TRUE(shader);
    ComputePipeline::Descriptor pipelineDesc{};
    pipelineDesc.cs = shader.Get();
    CounterPtr<ComputePipeline> pipeline(device->CreatePipelineState(pipelineDesc));
    ASSERT_TRUE(pipeline);

    FrameGraphBuilder builder;
    auto              storage = StorageBufferOf();
    const auto        declared =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, storage, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
    auto callback      = std::make_shared<D3D12CustomComputeEncoder>();
    callback->device   = device;
    callback->shader   = shader;
    callback->pipeline = pipeline;
    auto       readback = BufferOf(false);
    const auto target =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    FrameCustomPass custom{"custom compute"};
    custom.encoder = callback;
    custom.buffers.push_back({0, 0, {declared, 0, 64}, 0, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom(std::move(custom))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{declared, target, 0, 0, 64})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 64})));
    const auto req   = MakeBufferReadback(readback, 64);
    const auto rbs   = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, std::span{&req, 1});
    const auto bytes = ExtractReadback(rbs);
    ASSERT_EQ(bytes.size(), 64u);
    uint32_t values[4]{};
    std::memcpy(values, bytes.data(), sizeof(values));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(values[i], i + 7);
}

TEST_F(D3D12FrameCompilerTest, ComputeGpuUniformsUseConstantStateAndValidRootParameters)
{
    for (const bool dynamic : {false, true}) {
        const auto shader = CompileGpuComputeShader(*context, kGpuComputeUniformSource, "CSMain", ComputeUniformPolicies(dynamic));
        ASSERT_TRUE(shader.IsValid());
        auto [graph, readback] = ComputeUniformGraph(*context, shader, dynamic);
        ASSERT_TRUE(graph);
        const auto req = MakeBufferReadback(readback, 16);
        const auto rbs = Execute(
            std::move(graph),
            [&](const D3D12CompiledFrame &plan) {
                const auto &task    = plan.encoder->tasks[1];
                const auto *compute = std::get_if<D3D12ComputeStep>(&task.operation);
                ASSERT_TRUE(compute);
                EXPECT_EQ(compute->tables.size(), dynamic ? 1u : 2u);
                EXPECT_EQ(compute->uniforms.size(), dynamic ? 2u : 0u);
                for (const auto &table : compute->tables)
                    EXPECT_NE(table.root, UINT32_MAX);
                EXPECT_TRUE(std::any_of(task.before.begin(), task.before.end(), [](const auto &barrier) {
                    return barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                           barrier.Transition.StateAfter == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
                }));
            },
            std::span{&req, 1});
        const auto bytes = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 16u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], 81u + i);
    }
}

TEST_F(D3D12FrameCompilerTest, ConsecutiveComputeUavAccessesSynchronizeBuffersAndImages)
{
    FrameGraphBuilder builder;
    const auto        storage =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, StorageBufferOf(), CopyBufferState::COMMON, CopyBufferState::COMMON, false));
    const auto image    = std::get<GraphImageHandle>(builder.Import(StorageImageOf()));
    const auto imgShdr  = ComputeImageShaderOf();
    ASSERT_TRUE(imgShdr.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, imgShdr)));
    for (const bool accumulate : {false, true}) {
        const auto bufShdr = ComputeShaderOf(accumulate);
        ASSERT_TRUE(bufShdr.IsValid());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, bufShdr)));
        FrameComputePass    pass;
        ComputeBindingDraft passBindings;
        pass.shader   = bufShdr;
        pass.dispatch = CmdDispatch{4, 1, 1};
        passBindings.buffers.push_back({0, 0, {storage, 0, 16}, 0, accumulate ? FrameAccessMode::READ_WRITE : FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(passBindings))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(pass))));
        FrameComputePass    fill;
        ComputeBindingDraft fillBindings;
        fill.shader   = imgShdr;
        fill.dispatch = CmdDispatch{8, 8, 1};
        fillBindings.images.push_back({0, 0, image, {}, accumulate ? FrameAccessMode::READ_WRITE : FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(fill, std::move(fillBindings))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(fill))));
    }
    auto       readback = BufferOf(false);
    const auto target =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({storage, target, 0, 0, 16})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({target, 0, 16})));
    auto                                   imageReadback = Readback(builder, image);
    const std::array<ReadbackRequest, 2>   reqs{MakeBufferReadback(readback, 16, 0, 1), MakeBufferReadback(imageReadback, 256, 0, 2)};
    const auto                             rbs = Execute(
        std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()),
        [](const D3D12CompiledFrame &plan) {
            for (const auto index : {2u, 3u}) {
                const auto &barriers = plan.encoder->tasks[index].before;
                EXPECT_TRUE(std::any_of(barriers.begin(), barriers.end(),
                                        [](const auto &barrier) { return barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && barrier.UAV.pResource; }));
            }
        },
        reqs);
    const auto bytes = ExtractReadback(rbs, 1);
    ASSERT_EQ(bytes.size(), 16u);
    uint32_t values[4]{};
    std::memcpy(values, bytes.data(), sizeof(values));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(values[i], 107u + i);
    const auto pixels = ExtractReadback(rbs, 2);
    ASSERT_EQ(pixels.size(), 256u);
    EXPECT_EQ(pixels[1], 255u);
}

TEST_F(D3D12FrameCompilerTest, ComputeRasterInterleavingIsStableAcrossWorkerCounts)
{
    struct Result {
        std::array<uint32_t, 4> values{};
        std::array<uint8_t, 4>  pixel{};
    };
    auto run = [&](uint32_t workers) {
        ResetContext(workers);
        FrameGraphBuilder builder;
        const auto        image         = std::get<GraphImageHandle>(builder.Import(ImageOf()));
        const auto        rasterShader  = ShaderOf();
        const auto        computeShader = ComputeShaderOf();
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, rasterShader)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
        FrameRasterPass raster;
        raster.color = image;
        raster.draws.push_back({rasterShader, {}, {3, 1, 0, 0}, {}});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
        auto       storage = StorageBufferOf();
        const auto source =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, storage, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        FrameComputePass    compute;
        ComputeBindingDraft computeBindings;
        compute.shader   = computeShader;
        compute.dispatch = CmdDispatch{4, 1, 1};
        computeBindings.buffers.push_back({0, 0, {source, 0, 64}, 0, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
        auto       imageReadback = Readback(builder, image);
        auto       host          = BufferOf(false);
        const auto target =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, host, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{source, target, 0, 0, 64})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 64})));
        const std::array<ReadbackRequest, 2> reqs{MakeBufferReadback(host, 16, 0, 1), MakeBufferReadback(imageReadback, 4, 0, 2)};
        const auto                           rbs = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, reqs);
        Result                               result;
        const auto                           valBytes = ExtractReadback(rbs, 1);
        if (valBytes.size() >= sizeof(result.values))
            std::memcpy(result.values.data(), valBytes.data(), sizeof(result.values));
        const auto pixBytes = ExtractReadback(rbs, 2);
        if (pixBytes.size() >= sizeof(result.pixel))
            std::memcpy(result.pixel.data(), pixBytes.data(), sizeof(result.pixel));
        return result;
    };
    const auto serial   = run(1);
    const auto parallel = run(2);
    EXPECT_EQ(serial.values, parallel.values);
    EXPECT_EQ(serial.pixel, parallel.pixel);
    EXPECT_EQ(serial.values[0], 7u);
    EXPECT_EQ(serial.pixel[0], 255u);
    EXPECT_EQ(serial.pixel[1], 0u);
    EXPECT_EQ(serial.pixel[2], 0u);
}

TEST_F(D3D12FrameCompilerTest, SerialAndParallelProduceSameOrderedPixels)
{
    for (uint32_t workers : {1u, 2u}) {
        ResetContext(workers);
        for (uint32_t round = 0; round < 3; ++round) {
            auto [graph, buffer] = Graph();
            const auto req       = MakeBufferReadback(buffer, 256);
            const auto rbs       = Execute(std::move(graph), {}, std::span{&req, 1});
            const auto pixels    = ExtractReadback(rbs);
            ASSERT_EQ(pixels.size(), 256u);
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 8; ++x) {
                    const auto i = (y * 8 + x) * 4;
                    EXPECT_EQ(pixels[i], x < 4 ? 0 : 255);
                    EXPECT_EQ(pixels[i + 1], x < 4 ? 255 : 0);
                    EXPECT_EQ(pixels[i + 2], 0);
                    EXPECT_EQ(pixels[i + 3], 255);
                }
        }
    }
}

TEST_F(D3D12FrameCompilerTest, TightRowsUploadReadbackAndIntermediateLoad)
{
    FrameGraphBuilder builder;
    const auto        image  = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    auto              upload = BufferOf(true, 260);
    std::array<uint8_t, 260> uploadData{};
    for (uint32_t i = 0; i < 256; ++i)
        uploadData[i + 4] = static_cast<uint8_t>(i);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, std::as_bytes(std::span{uploadData}))));
    const auto source =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
    BufferImageCopy region{};
    region.bufferOffset    = 4;
    region.subRange.layers = 1;
    region.imageExtent     = {8, 8, 1};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        builder.Copy(BufferImageCopyPass{source, image, region, ImageCopyDirection::BUFFER_TO_IMAGE})));
    auto            before = Readback(builder, image);
    const auto      shader = ShaderOf();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    FrameRasterPass pass;
    pass.color = image;
    pass.load  = LoadOp::LOAD;
    pass.draws.push_back({shader, {}, {3, 1, 0, 0}, {{4, 0}, {4, 8}}});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    auto                                 after = Readback(builder, image);
    const std::array<ReadbackRequest, 2> reqs{MakeBufferReadback(before, 256, 0, 1), MakeBufferReadback(after, 256, 0, 2)};
    const auto                           rbs = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), {}, reqs);
    const auto                           beforePixels = ExtractReadback(rbs, 1);
    ASSERT_EQ(beforePixels.size(), 256u);
    for (uint32_t i = 0; i < 256; ++i)
        EXPECT_EQ(beforePixels[i], static_cast<uint8_t>(i));
    const auto afterPixels = ExtractReadback(rbs, 2);
    ASSERT_EQ(afterPixels.size(), 256u);
    for (uint32_t i = 0; i < 256; ++i) {
        const uint8_t red[4] = {255, 0, 0, 255};
        EXPECT_EQ(afterPixels[i], (i / 4) % 8 < 4 ? static_cast<uint8_t>(i) : red[i % 4]);
    }
}

TEST_F(D3D12FrameCompilerTest, AlignedFourKUploadAndReadbackNeedNoScratch)
{
    ResetContext(1, 1, 32);
    Image::Descriptor descriptor;
    descriptor.extent       = {3840, 2160, 1};
    const auto       region = CopyRegion(3840, 2160, 0, 15360);
    const std::array uploads{CopyPatch{region, 17}};
    const std::array reads{region};
    CopyRoundTrip    result;
    BuildCopyRoundTrip(result, descriptor, uploads, reads);
    ASSERT_TRUE(result.graph);
    EXPECT_GT(result.expected.size(), 16u * 1024 * 1024);
    const auto req = MakeBufferReadback(result.readback, result.readbackSize);
    const auto rbs = Execute(
        result.graph,
        [](const D3D12CompiledFrame &frame) {
            const auto copies = ImageCopies(frame);
            ASSERT_EQ(copies.size(), 2u);
            for (const auto *copy : copies) {
                EXPECT_TRUE(copy->direct);
                EXPECT_FALSE(copy->scratch);
                EXPECT_EQ(copy->footprint.Offset, 0u);
                EXPECT_EQ(copy->footprint.Footprint.RowPitch, 15360u);
            }
            EXPECT_TRUE(copies.front()->upload);
            EXPECT_FALSE(copies.back()->upload);
        },
        std::span{&req, 1});
    ExpectCopyBytes(result, ExtractReadback(rbs));
}

TEST_F(D3D12FrameCompilerTest, AlignedPaddedPartialSubresourcePreservesImageAndBufferGuards)
{
    ResetContext(1, 1, 32);
    Image::Descriptor descriptor;
    descriptor.extent      = {16, 12, 1};
    descriptor.mipLevels   = 2;
    descriptor.arrayLayers = 2;
    std::vector<CopyPatch>       uploads;
    std::vector<BufferImageCopy> reads;
    for (uint32_t layer = 0; layer < 2; ++layer)
        for (uint32_t level = 0; level < 2; ++level) {
            const uint32_t index = layer * 2 + level;
            uploads.push_back({CopyRegion(16 >> level, 12 >> level, 4096 + index * 4096, 256, level, layer), static_cast<uint8_t>(index * 29)});
            reads.push_back(CopyRegion(16 >> level, 12 >> level, 512 + index * 8192, 512, level, layer));
        }
    uploads.push_back({CopyRegion(3, 2, 512, 512, 1, 1, 2, 1), 193});
    reads.push_back(CopyRegion(3, 2, 32768, 768, 1, 1, 2, 1));
    CopyRoundTrip result;
    BuildCopyRoundTrip(result, descriptor, uploads, reads);
    ASSERT_TRUE(result.graph);
    const auto req = MakeBufferReadback(result.readback, result.readbackSize);
    const auto rbs = Execute(
        result.graph,
        [](const D3D12CompiledFrame &frame) {
            const auto copies = ImageCopies(frame);
            ASSERT_EQ(copies.size(), 10u);
            uint32_t partialCopies = 0, readbackCopies = 0;
            for (const auto *copy : copies) {
                EXPECT_TRUE(copy->direct);
                EXPECT_FALSE(copy->scratch);
                EXPECT_EQ(copy->footprint.Offset, copy->bufferOffset);
                EXPECT_EQ(copy->footprint.Footprint.RowPitch, copy->bufferRowPitch);
                EXPECT_NE(copy->bufferOffset, 0u);
                if (!copy->upload) {
                    ++readbackCopies;
                    EXPECT_EQ(copy->bufferRowPitch, copy->imageBox.left ? 768u : 512u);
                    EXPECT_EQ(copy->bufferOffset, copy->imageBox.left ? 32768u : 512u + copy->subresource * 8192u);
                }
                if (copy->imageBox.left) {
                    ++partialCopies;
                    EXPECT_EQ(copy->subresource, 3u);
                    EXPECT_EQ(copy->imageBox.left, 2u);
                    EXPECT_EQ(copy->imageBox.top, 1u);
                    EXPECT_EQ(copy->imageBox.right, 5u);
                    EXPECT_EQ(copy->imageBox.bottom, 3u);
                }
            }
            EXPECT_EQ(partialCopies, 2u);
            EXPECT_EQ(readbackCopies, 5u);
        },
        std::span{&req, 1});
    ExpectCopyBytes(result, ExtractReadback(rbs));
}

TEST_F(D3D12FrameCompilerTest, UnalignedUploadAndReadbackPreservePaddingAndGuards)
{
    ResetContext(1, 1, 32);
    Image::Descriptor descriptor;
    descriptor.extent = {8, 8, 1};
    const std::array uploads{CopyPatch{CopyRegion(8, 8, 4, 36), 97}};
    const std::array reads{CopyRegion(8, 8, 12, 40)};
    CopyRoundTrip    result;
    BuildCopyRoundTrip(result, descriptor, uploads, reads);
    ASSERT_TRUE(result.graph);
    const auto req = MakeBufferReadback(result.readback, result.readbackSize);
    const auto rbs = Execute(
        result.graph,
        [](const D3D12CompiledFrame &frame) {
            const auto copies = ImageCopies(frame);
            ASSERT_EQ(copies.size(), 2u);
            for (const auto *copy : copies) {
                EXPECT_FALSE(copy->direct);
                EXPECT_TRUE(copy->scratch);
                EXPECT_EQ(copy->footprint.Footprint.RowPitch, 256u);
                EXPECT_EQ(copy->rowBytes, 32u);
            }
            EXPECT_EQ(copies[0]->footprint.Offset, 0u);
            EXPECT_EQ(copies[1]->footprint.Offset, 2048u);
            EXPECT_EQ(copies[0]->bufferOffset, 4u);
            EXPECT_EQ(copies[1]->bufferOffset, 12u);
        },
        std::span{&req, 1});
    ExpectCopyBytes(result, ExtractReadback(rbs));
}

TEST_F(D3D12FrameCompilerTest, UnalignedScratchExhaustionRollsBackBeforeMixedCopyRecovery)
{
    ResetContext(1, 1, 32);
    Image::Descriptor descriptor;
    descriptor.extent = {2048, 1280, 1};
    const std::array reads{CopyRegion(2048, 1280, 12, 8200)};
    const std::array failingUploads{CopyPatch{CopyRegion(2048, 1280, 4, 8196), 41}};
    CopyRoundTrip    failing;
    BuildCopyRoundTrip(failing, descriptor, failingUploads, reads);
    ASSERT_TRUE(failing.graph);
    DxProbe    probe(*device);
    const auto lease  = Begin();
    const auto failed = context->CompileFrame(lease, failing.graph);
    ASSERT_TRUE(std::holds_alternative<FrameError>(failed));
    const auto &error = std::get<FrameError>(failed);
    EXPECT_EQ(error.code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(error.message, "DX12 image copy scratch allocation failed (requested=10485760, used=10485760, budget=16777216)");
    EXPECT_EQ(probe.createdLists, 0u);
    EXPECT_EQ(probe.submits, 0u);
    const std::array retryUploads{CopyPatch{CopyRegion(2048, 1280, 512, 8192), 41}};
    CopyRoundTrip    retry;
    BuildCopyRoundTrip(retry, descriptor, retryUploads, reads);
    ASSERT_TRUE(retry.graph);
    auto compiled = context->CompileFrame(lease, retry.graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto       plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto copies = ImageCopies(*static_cast<const D3D12CompiledFrame *>(plan.get()));
    ASSERT_EQ(copies.size(), 2u);
    EXPECT_TRUE(copies[0]->direct);
    EXPECT_FALSE(copies[0]->scratch);
    EXPECT_FALSE(copies[1]->direct);
    ASSERT_TRUE(copies[1]->scratch);
    EXPECT_EQ(copies[1]->footprint.Offset, 0u);
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = Collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const auto req      = MakeBufferReadback(retry.readback, retry.readbackSize);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));
    Complete();
    EXPECT_EQ(probe.submits, 1u);
    ExpectCopyBytes(retry, ExtractReadback(context->ConsumeCompletedReadbacks()));
}

TEST_F(D3D12FrameCompilerTest, OversizedSingleRowPitchRejectsWithoutChangingReadbackAndLeaseRecovers)
{
    ResetContext(1, 1, 32);
    Image::Descriptor descriptor;
    descriptor.extent       = {8, 1, 1};
    const auto       region = CopyRegion(8, 1, 0, 256);
    const std::array uploads{CopyPatch{region, 73}};
    const std::array reads{region};
    CopyRoundTrip    original;
    BuildCopyRoundTrip(original, descriptor, uploads, reads);
    ASSERT_TRUE(original.graph);
    const auto origReq = MakeBufferReadback(original.readback, original.readbackSize);
    const auto origRbs = Execute(original.graph, {}, std::span{&origReq, 1});
    ExpectCopyBytes(original, ExtractReadback(origRbs));
    DxProbe    probe(*device);
    const auto lease = Begin();
    for (const auto direction : {ImageCopyDirection::BUFFER_TO_IMAGE, ImageCopyDirection::IMAGE_TO_BUFFER}) {
        SCOPED_TRACE(static_cast<uint32_t>(direction));
        FrameGraphBuilder builder;
        auto              image = ImageOf();
        image.initial           = ImageLayout::TRANSFER_SRC;
        image.initialized       = true;
        const auto imageHandle  = std::get<GraphImageHandle>(builder.Import(image));
        const auto source       = BufferOf(true, 32);
        ASSERT_TRUE(source.IsValid());
        const auto buffer       = direction == ImageCopyDirection::BUFFER_TO_IMAGE ? source : original.readback;
        const auto state        = direction == ImageCopyDirection::BUFFER_TO_IMAGE ? CopyBufferState::HOST_WRITE : CopyBufferState::HOST_READ;
        const auto bufferHandle = std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, buffer, state, state, true));
        auto       invalidRegion      = region;
        invalidRegion.bufferRowLength = 1u << 30;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{bufferHandle, imageHandle, invalidRegion, direction, true})));
        auto frozen = builder.Freeze();
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
        const auto rejected = context->CompileFrame(lease, std::get<std::shared_ptr<const FrozenFrameGraph>>(std::move(frozen)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
        EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::COMPILE_FAILED);
        EXPECT_TRUE(
            std::get<FrameError>(rejected).message.starts_with("pass=0: Image copy row pitch exceeds the supported byte range image=0 graph="));
        EXPECT_EQ(probe.createdLists, 0u);
        EXPECT_EQ(probe.submits, 0u);
    }
    CopyRoundTrip retry;
    BuildCopyRoundTrip(retry, descriptor, uploads, reads);
    ASSERT_TRUE(retry.graph);
    auto compiled = context->CompileFrame(lease, retry.graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto       plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto copies = ImageCopies(*static_cast<const D3D12CompiledFrame *>(plan.get()));
    ASSERT_EQ(copies.size(), 2u);
    for (const auto *copy : copies) {
        EXPECT_TRUE(copy->direct);
        EXPECT_FALSE(copy->scratch);
        EXPECT_EQ(copy->footprint.Footprint.RowPitch, 256u);
    }
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = Collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const std::array<ReadbackRequest, 2> reqs{MakeBufferReadback(original.readback, original.readbackSize, 0, 1),
                                              MakeBufferReadback(retry.readback, retry.readbackSize, 0, 2)};
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, reqs)));
    Complete();
    EXPECT_EQ(probe.submits, 1u);
    const auto rbs = context->ConsumeCompletedReadbacks();
    ExpectCopyBytes(original, ExtractReadback(rbs, 1));
    ExpectCopyBytes(retry, ExtractReadback(rbs, 2));
}

TEST_F(D3D12FrameCompilerTest, ActualWorkersOverlapAndListsSubmitInPlanOrder)
{
    ResetContext(2, 2, 4);
    DxProbe probe(*device);
    probe.gateBegins = true;
    probe.delayFirst = true;
    Finally release{[&] {
        probe.Release();
        context.reset();
    }};
    auto [graph, buffer] = Graph();
    Execute(std::move(graph));
    EXPECT_GE(probe.maximum, 2u);
    EXPECT_EQ(probe.threads.size(), 2u);
    EXPECT_FALSE(probe.threads.contains(probe.coordinator));
    EXPECT_NE(probe.finishOrder.front(), 0u);
    EXPECT_EQ(probe.order, (std::vector<uint32_t>{0, 32, 64, 68}));
    EXPECT_LE(probe.allocators.size(), 2u);
    EXPECT_EQ(probe.submits, 1u);
}

TEST_F(D3D12FrameCompilerTest, LeaseBudgetsRollbackFailedCompilationAndReuseOnlyAfterRetirement)
{
    ResetContext(2, 1, 32, /*renderTargets=*/1);
    DxProbe probe(*device);
    auto    lease = Begin();
    EXPECT_EQ(std::get<FrameError>(context->CompileFrame(lease, Graph().first)).code, FrameErrorCode::OUT_OF_MEMORY);
    FrameGraphBuilder builder;
    FrameGraphImage   bigImage;
    bigImage.descriptor.format = PixelFormat::RGBA8_UNORM;
    bigImage.descriptor.extent = {2048, 1280, 1};
    bigImage.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
    bigImage.image             = CreateBackendImage(*context, bigImage.descriptor);
    ASSERT_TRUE(bigImage.image.IsValid());
    const auto      image = std::get<GraphImageHandle>(builder.Import(std::move(bigImage)));
    FrameRasterPass pass;
    pass.color = image;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    const auto addLargeUnalignedReadback = [&]() {
        const uint64_t sz  = 12u + 1280ull * 8200ull + 64ull;
        const auto     buf = BufferOf(false, sz);
        const auto     h =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, buf, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto region = CopyRegion(2048, 1280, 12, 8200);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{h, image, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{h, 12, 8192})));
    };
    addLargeUnalignedReadback();
    addLargeUnalignedReadback();
    auto twoCopies = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    EXPECT_EQ(std::get<FrameError>(context->CompileFrame(lease, twoCopies)).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(probe.createdLists, 0u);
    EXPECT_EQ(probe.submits, 0u);
    ID3D12DescriptorHeap *previousHeap    = nullptr;
    Buffer               *previousScratch = nullptr;
    for (uint32_t round = 0; round < 2; ++round) {
        auto [graph, buffer] = Graph(false);
        auto compiled        = context->CompileFrame(lease, std::move(graph));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto        plan    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        const auto &encoder = *static_cast<D3D12CompiledFrame *>(plan.get())->encoder;
        const auto &copy    = std::get<D3D12ImageCopyStep>(encoder.tasks.back().operation);
        EXPECT_EQ(copy.footprint.Offset, 0u);
        if (round) {
            EXPECT_EQ(encoder.renderTargets.Get(), previousHeap);
            EXPECT_EQ(copy.scratch.Get(), previousScratch);
        }
        previousHeap    = encoder.renderTargets.Get();
        previousScratch = copy.scratch.Get();
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = Collect(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        const auto req      = MakeBufferReadback(buffer, 256);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));
        EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
        Complete();
        const auto pixels = ExtractReadback(context->ConsumeCompletedReadbacks());
        ASSERT_EQ(pixels.size(), 256u);
        for (uint32_t i = 0; i < 64; ++i) {
            EXPECT_EQ(pixels[i * 4], 0u);
            EXPECT_EQ(pixels[i * 4 + 1], 255u);
        }
        lease = Begin();
    }
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_F(D3D12FrameCompilerTest, TwoInflightSlotsKeepTheirAllocatorsAndResources)
{
    DxProbe             probe(*device);
    ComPtr<ID3D12Fence> gate;
    ASSERT_TRUE(SUCCEEDED(device->GetNativeHandle()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))));
    auto *queue = static_cast<D3D12Queue *>(device->GetQueue(QueueType::GRAPHICS))->GetNativeHandle();
    ASSERT_TRUE(SUCCEEDED(queue->Wait(gate.Get(), 1)));
    Finally release{[&] {
        gate->Signal(1);
        context.reset();
    }};
    std::array<std::weak_ptr<const void>, 2> weak;
    for (uint32_t i = 0; i < 2; ++i) {
        auto [graph, buffer] = Graph();
        weak[i]              = TrackGraphGpuPayload(graph);
        auto collected       = Collect(Dispatch(std::move(graph)));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
        for (const auto &[allocator, owner] : probe.allocators)
            probe.protectedAllocators.insert(allocator);
    }
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
    for (const auto &entry : weak)
        EXPECT_FALSE(entry.expired());
    ASSERT_TRUE(SUCCEEDED(gate->Signal(1)));
    Complete(2);
    for (const auto &entry : weak)
        EXPECT_TRUE(entry.expired());
    probe.protectedAllocators.clear();
    auto [graph, buffer] = Graph();
    Execute(std::move(graph));
    EXPECT_GT(probe.resets, 0u);
}

TEST_F(D3D12FrameCompilerTest, CoarseBatchingAdaptsToTightRecordingBudgetAndLargeDrawScenes)
{
    // Tight budget (2 command lists) coalesces the fragmented graph instead of failing with OOM.
    {
        ResetContext(2, 1, 2);
        DxProbe probe(*device);
        auto [graph, buffer] = Graph();
        const auto req       = MakeBufferReadback(buffer, 256);
        const auto rbs       = Execute(
            std::move(graph),
            [](const D3D12CompiledFrame &plan) { EXPECT_LE(plan.encoder->batches.size(), 2u); },
            std::span{&req, 1});
        EXPECT_LE(probe.begun, 2u);
        EXPECT_LE(probe.allocators.size(), 2u);
        EXPECT_EQ(probe.submits, 1u);
        const auto pixels = ExtractReadback(rbs);
        ASSERT_EQ(pixels.size(), 256u);
        EXPECT_EQ(pixels[0], 0u);
        EXPECT_EQ(pixels[1], 255u);
        EXPECT_EQ(pixels[4 * 4], 255u);
        EXPECT_EQ(pixels[4 * 4 + 1], 0u);
    }
    // Budget=1 falls back to a single inline command list on the coordinator thread.
    {
        ResetContext(2, 1, 1);
        DxProbe probe(*device);
        auto [graph, buffer] = Graph();
        Execute(std::move(graph), [](const D3D12CompiledFrame &plan) { EXPECT_EQ(plan.encoder->batches.size(), 1u); });
        EXPECT_EQ(probe.begun, 1u);
        EXPECT_EQ(probe.threads.size(), 1u);
        EXPECT_TRUE(probe.threads.contains(probe.coordinator));
    }
    // Large draw scene exceeding old fixed 32-draw chunk cap scales cleanly within budget=4 and 1 allocator/worker.
    {
        ResetContext(2, 1, 4);
        DxProbe           probe(*device);
        FrameGraphBuilder builder;
        const auto        image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
        const auto        red = ShaderOf(), green = ShaderOf(true);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
        FrameRasterPass heavy;
        heavy.color = image;
        for (uint32_t i = 0; i < 320; ++i)
            heavy.draws.push_back({i == 319 ? green : red, {}, {3, 1, 0, i}, {}});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(heavy))));
        for (uint32_t i = 0; i < 10; ++i) {
            FrameRasterPass tiny;
            tiny.color = image;
            tiny.load  = LoadOp::LOAD;
            tiny.draws.push_back({i == 9 ? red : green, {}, {3, 1, 0, 320 + i}, {{4, 0}, {4, 8}}});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(tiny))));
        }
        auto       readback = Readback(builder, image);
        const auto req      = MakeBufferReadback(readback, 256);
        const auto rbs      = Execute(
            std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()),
            [](const D3D12CompiledFrame &plan) {
                EXPECT_LE(plan.encoder->batches.size(), 4u);
                EXPECT_GE(plan.encoder->batches.size(), 2u);
            },
            std::span{&req, 1});
        EXPECT_LE(probe.begun, 4u);
        EXPECT_LE(probe.allocators.size(), 2u);
        const auto pixels = ExtractReadback(rbs);
        ASSERT_EQ(pixels.size(), 256u);
        EXPECT_EQ(pixels[0], 0u);
        EXPECT_EQ(pixels[1], 255u);
        EXPECT_EQ(pixels[4 * 4], 255u);
        EXPECT_EQ(pixels[4 * 4 + 1], 0u);
    }
}

TEST_F(D3D12FrameCompilerTest, NativeEncodingFaultsDrainAndRetryIncludingPoisonedLists)
{
    for (auto fault :
         {DxProbe::Fault::ALLOCATOR, DxProbe::Fault::LIST, DxProbe::Fault::RESET_ALLOCATOR, DxProbe::Fault::BEGIN, DxProbe::Fault::END}) {
        SCOPED_TRACE(static_cast<int>(fault));
        ResetContext(2, 1);
        if (fault == DxProbe::Fault::RESET_ALLOCATOR) {
            auto [g, b] = Graph();
            Execute(std::move(g));
        }
        DxProbe probe(*device);
        probe.fault = fault;
        Finally cleanup{[&] { context.reset(); }};
        auto [graph, buffer]                             = Graph();
        const std::weak_ptr<const FrozenFrameGraph> weak = graph;
        const auto                                  ticket = Dispatch(std::move(graph));
        auto                                        result = Collect(ticket);
        ASSERT_TRUE(std::holds_alternative<EncodingFailed>(result));
        EXPECT_EQ(std::get<EncodingFailed>(result).error.cause.nativeCode, E_OUTOFMEMORY);
        EXPECT_EQ(probe.concurrent, 0u);
        EXPECT_EQ(probe.submits, 0u);
        EXPECT_TRUE(weak.expired());
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(ticket)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(ticket.frame.slot)));
        probe.fault          = DxProbe::Fault::NONE;
        auto [retry, output] = Graph();
        Execute(std::move(retry));
        EXPECT_EQ(probe.submits, 1u);
    }
}

TEST_F(D3D12FrameCompilerTest, DeviceLossDominatesEarlierOomAndCancellation)
{
    ResetContext(2, 1);
    DxProbe probe(*device);
    probe.gateBegins  = true;
    probe.holdEnd     = true;
    probe.endFailures = {{0, E_OUTOFMEMORY}, {32, DXGI_ERROR_DEVICE_REMOVED}};
    Finally release{[&] {
        probe.Release();
        context.reset();
    }};
    auto [graph, buffer]                             = Graph();
    const std::weak_ptr<const FrozenFrameGraph> weak = graph;
    const auto                                  ticket = Dispatch(std::move(graph));
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.cv.wait_for(lock, 5s, [&] { return probe.held && probe.finished; }));
    }
    EXPECT_TRUE(std::holds_alternative<FramePending>(context->TryCollectEncode(ticket)));
    EXPECT_FALSE(weak.expired());
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    probe.Release();
    auto result = Collect(ticket);
    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(result));
    EXPECT_EQ(std::get<EncodingFailed>(result).error.cause.code, GpuErrorCode::DEVICE_LOST);
    EXPECT_EQ(std::get<EncodingFailed>(result).error.cause.nativeCode, DXGI_ERROR_DEVICE_REMOVED);
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(probe.submits, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(ticket.frame.slot)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
}

TEST_F(D3D12FrameCompilerTest, WrongTicketsAndLateCancellationDoNotConsumeAnotherSession)
{
    ResetContext(2, 1, 4);
    DxProbe probe(*device);
    probe.gateBegins = true;
    probe.holdEnd    = true;
    Finally release{[&] {
        probe.Release();
        context.reset();
    }};
    auto [graph, buffer] = Graph();
    const auto ticket    = Dispatch(std::move(graph));
    for (uint32_t field = 0; field < 6; ++field) {
        auto wrong = ticket;
        if (field == 0)
            ++wrong.frame.slot.slot;
        if (field == 1)
            ++wrong.frame.slot.generation;
        if (field == 2)
            ++wrong.frame.slot.epoch;
        if (field == 3)
            ++wrong.frame.graphId;
        if (field == 4)
            ++wrong.frame.planId;
        if (field == 5)
            ++wrong.sessionId;
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(wrong)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(wrong)));
    }
    probe.Release();
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.cv.wait_for(lock, 5s, [&] { return probe.finished == 4; }));
    }
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(Collect(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(ticket.frame.slot)));
    auto [next, output]   = Graph();
    const auto nextTicket = Dispatch(std::move(next));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(ticket)));
    auto result = Collect(nextTicket);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(result));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(result));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(nextTicket)));
    EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(context->SubmitFrame(recorded)));
    Complete();
}

TEST_F(D3D12FrameCompilerTest, UncertainSubmissionAndQueryFailureQuarantineUntilTeardown)
{
    for (bool uncertain : {false, true}) {
        ResetContext(2, 1);
        DxProbe probe(*device);
        Finally cleanup{[&] {
            probe.queryOverride = false;
            context.reset();
        }};
        auto [graph, buffer]                    = Graph();
        const std::weak_ptr<const void> weak    = TrackGraphGpuPayload(graph);
        const auto                      ticket  = Dispatch(std::move(graph));
        auto                            collected = Collect(ticket);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded    = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        probe.failSignal = uncertain;
        auto submitted   = context->SubmitFrame(recorded);
        ASSERT_EQ(std::holds_alternative<SubmissionIndeterminate>(submitted), uncertain);
        ASSERT_EQ(std::holds_alternative<SubmissionAccepted>(submitted), !uncertain);
        EXPECT_FALSE(recorded);
        EXPECT_EQ(probe.submits, 1u);
        probe.queryOverride = true;
        probe.queryValue    = 0;
        std::array<FrameCompletion, 1> output;
        EXPECT_EQ(context->PollCompletedFrames(output), 0u);
        EXPECT_FALSE(weak.expired());
        probe.queryValue = UINT64_MAX;
        ASSERT_EQ(context->PollCompletedFrames(output), 1u);
        EXPECT_EQ(output[0].status, FrameCompletionStatus::DEVICE_LOST);
        EXPECT_EQ(context->PollCompletedFrames(output), 0u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
        EXPECT_FALSE(weak.expired());
        probe.queryOverride = false;
        context.reset();
        EXPECT_TRUE(weak.expired());
    }
}

TEST_F(D3D12FrameCompilerTest, TeardownDrainsWorkersBeforeReleasingNativeStorage)
{
    DxProbe probe(*device);
    probe.gateBegins = true;
    probe.holdEnd    = true;
    probe.holdIdle   = true;
    std::future<void> teardown;
    Finally           release{[&] {
        probe.Release();
        {
            std::lock_guard lock(probe.mutex);
            probe.releaseIdle = true;
            probe.cv.notify_all();
        }
        if (teardown.valid())
            teardown.wait();
        context.reset();
    }};
    auto [graph, buffer]                             = Graph();
    const std::weak_ptr<const FrozenFrameGraph> weak = graph;
    Dispatch(std::move(graph));
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.cv.wait_for(lock, 5s, [&] { return probe.held > 0; }));
    }
    teardown = std::async(std::launch::async, [owned = std::move(context)]() mutable { owned.reset(); });
    EXPECT_EQ(teardown.wait_for(20ms), std::future_status::timeout);
    EXPECT_FALSE(weak.expired());
    probe.Release();
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.cv.wait_for(lock, 5s, [&] { return probe.idleEntered; }));
        EXPECT_EQ(probe.concurrent, 0u);
        EXPECT_EQ(probe.submits, 0u);
        probe.releaseIdle = true;
        probe.cv.notify_all();
    }
    EXPECT_EQ(teardown.wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(weak.expired());
}

TEST_F(D3D12FrameCompilerTest, CustomDeviceLossSurvivesCommandCloseFailure)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            return FrameError{FrameErrorCode::DEVICE_LOST, "Custom device loss"};
        }
    };
    DxProbe probe(*device);
    Finally cleanup{[&] { context.reset(); }};
    probe.fault = DxProbe::Fault::END;
    FrameGraphBuilder builder;
    const auto        buffer =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, StorageBufferOf(), CopyBufferState::COMMON, CopyBufferState::COMMON, false));
    FrameCustomPass pass;
    pass.encoder = std::make_shared<Callback>();
    pass.buffers.push_back({0, 0, {buffer, 0, 16}, 0, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE});
    pass.sideEffect = true;
    builder.Custom(std::move(pass));
    const auto lease    = Begin();
    auto       compiled = context->CompileFrame(lease, std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto collected = Collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
    EXPECT_EQ(std::get<EncodingFailed>(collected).error.code, FrameErrorCode::DEVICE_LOST);
    EXPECT_TRUE(probe.injected);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
}

TEST_F(D3D12FrameCompilerTest, CompileFailuresPreserveNativeErrorsAndCloseLostDevice)
{
    for (auto fault : {DxProbe::Fault::PIPELINE, DxProbe::Fault::TARGETS}) {
        for (HRESULT error : {E_OUTOFMEMORY, DXGI_ERROR_DEVICE_REMOVED}) {
            ResetContext(2, 1);
            device->GetFramePipelineCache().Clear();
            DxProbe probe(*device);
            probe.fault          = fault;
            probe.compileFailure = error;
            auto [graph, buffer] = Graph(false);
            const auto lease     = Begin();
            auto       result    = context->CompileFrame(lease, std::move(graph));
            ASSERT_TRUE(std::holds_alternative<FrameError>(result));
            EXPECT_EQ(std::get<FrameError>(result).cause.nativeCode, error);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
            auto next = context->BeginFrameSlot();
            if (error == DXGI_ERROR_DEVICE_REMOVED)
                EXPECT_TRUE(std::holds_alternative<FrameError>(next));
            else {
                ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(next));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(std::get<BackendFrameSlot>(next))));
            }
            context.reset();
        }
    }
}

TEST_F(D3D12FrameCompilerTest, ComputeCreationPreservesNativeCauseAndAllowsOutOfMemoryRetry)
{
    for (const HRESULT failure : {E_OUTOFMEMORY, DXGI_ERROR_DEVICE_REMOVED}) {
        ResetContext(1, 1);
        device->GetFrameComputePipelineCache().Clear();
        auto shader = ComputeShaderOf();
        ASSERT_TRUE(shader.IsValid());
        FrameGraphBuilder builder;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
        const auto output =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, StorageBufferOf(), CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        FrameComputePass compute;
        compute.shader   = shader;
        compute.dispatch = CmdDispatch{4, 1, 1};
        ComputeBindingDraft bindings;
        bindings.buffers.push_back({0, 0, {output, 0, 64}, 0, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(bindings))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({output, 0, 64})));
        const auto graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        DxProbe    probe(*device);
        probe.fault          = DxProbe::Fault::COMPUTE_PIPELINE;
        probe.compileFailure = failure;
        const auto lease     = Begin();
        auto       compiled  = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
        const auto &error = std::get<FrameError>(compiled);
        EXPECT_EQ(error.cause.nativeCode, failure);
        EXPECT_EQ(error.cause.code, failure == E_OUTOFMEMORY ? GpuErrorCode::OUT_OF_MEMORY : GpuErrorCode::DEVICE_LOST);
        EXPECT_EQ(probe.computePipelines, 1u);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
        if (failure == E_OUTOFMEMORY) {
            Execute(graph);
            EXPECT_EQ(probe.computePipelines, 2u);
        } else {
            EXPECT_EQ(error.code, FrameErrorCode::COMPILE_FAILED);
            EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
        }
    }
}

TEST_F(D3D12FrameCompilerTest, DirectComputeRejectsUnknownAndDifferentDeviceBeforeNativeCreation)
{
    DynamicModule library("Aurora.DX12");
    ASSERT_TRUE(library.Load());
    const auto create = library.GetAddress<Instance::Impl *(*)()>("CreateInstance");
    ASSERT_TRUE(create);
    const std::unique_ptr<Instance::Impl> backend(create());
    ASSERT_TRUE(backend);
    ASSERT_TRUE(backend->Init({"D3D12 foreign shader test", "SkyEngine", false, API::DX12}));
    const auto releaseDevice = [](Device *value) {
        if (value) {
            value->Shutdown();
            delete value;
        }
    };
    const std::unique_ptr<Device, decltype(releaseDevice)> otherDevice(backend->CreateDevice({}), releaseDevice);
    ASSERT_TRUE(otherDevice);
    const auto cs = CompileGpuFunction(*otherDevice, kGpuComputeSource, ShaderStageFlagBit::CS, "CSMain");
    ASSERT_TRUE(cs);
    Shader::Descriptor descriptor{};
    descriptor.cs = cs.Get();
    const ShaderPtr foreign(otherDevice->CreateShader(descriptor));
    ASSERT_TRUE(foreign);
    ASSERT_EQ(foreign->GetDevice(), otherDevice.get());
    ASSERT_NE(foreign->GetDevice(), device);
    const ShaderPtr unknown(new Shader());
    DxProbe         probe(*device);
    for (auto *shader : {foreign.Get(), unknown.Get(), static_cast<Shader *>(nullptr)}) {
        CounterPtr<ComputePipeline> pipeline(device->CreatePipelineState(ComputePipeline::Descriptor{shader}));
        EXPECT_FALSE(pipeline);
    }
    EXPECT_EQ(probe.computePipelines, 0u);
}

TEST_F(D3D12FrameCompilerTest, UnsupportedLocalReadAndForeignResourcesAreExplicit)
{
    FrameGraphBuilder builder;
    auto              input = ImageOf();
    input.descriptor.usage |= ImageUsageFlagBit::INPUT_ATTACHMENT;
    input.image       = CreateBackendImage(*context, input.descriptor);
    input.initialized = true;
    input.initial     = ImageLayout::COLOR_ATTACHMENT;
    const auto      image = std::get<GraphImageHandle>(builder.Import(std::move(input)));
    FrameRasterPass pass;
    pass.color            = image;
    pass.load             = LoadOp::LOAD;
    pass.inputAttachments = {RasterInputAttachment{0, image, {}}};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(image)));
    const auto lease  = Begin();
    auto       result = context->CompileFrame(lease, std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()));
    ASSERT_TRUE(std::holds_alternative<FrameError>(result));
    EXPECT_EQ(std::get<FrameError>(result).code, FrameErrorCode::UNSUPPORTED);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    auto [graph, output] = Graph(false);
    auto data            = graph->GetData();
    data.images[0].image = ImageHandle{0, 1, context->GetDeviceEpoch() + 1};
    const auto next      = Begin();
    result               = context->CompileFrame(next, std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data)));
    ASSERT_TRUE(std::holds_alternative<FrameError>(result));
    EXPECT_EQ(std::get<FrameError>(result).code, FrameErrorCode::STALE_LEASE);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(next)));
}

TEST_F(D3D12FrameCompilerTest, WrongContextRejectsWithoutConsumingParallelRecording)
{
    ResetContext(2, 2, 4);
    DxProbe probe(*device);
    auto [graph, buffer]                             = Graph();
    const std::weak_ptr<const FrozenFrameGraph> weak = graph;
    const auto                                  ticket    = Dispatch(std::move(graph));
    auto                                        collected = Collect(ticket);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                            recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const auto                     *original = recorded.get();
    RenderBackendInit               otherInit{};
    otherInit.inflightFrames       = 1;
    otherInit.maxRecordingsPerSlot = 32;
    auto other = CreateTestBackend(*device, otherInit);
    ASSERT_TRUE(other);
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(other->SubmitFrame(recorded)));
    EXPECT_EQ(recorded.get(), original);
    EXPECT_FALSE(weak.expired());
    EXPECT_EQ(probe.submits, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(ticket.frame.slot)));
    const auto result = context->SubmitFrame(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(result));
    EXPECT_EQ(std::get<SubmissionAccepted>(result).token.serial, 1u);
    EXPECT_EQ(probe.submits, 1u);
    EXPECT_EQ(probe.begun, 4u);
    Complete();
    EXPECT_TRUE(weak.expired());
}

TEST_F(D3D12FrameCompilerTest, DeadRasterIsCulledBeforeNativePipelineCreation)
{
    auto [graph, buffer]      = Graph(false);
    auto data                 = graph->GetData();
    auto dead                 = std::get<FrameRasterPass>(data.passes.front());
    dead.draws.front().blend.blendEn = true;
    data.passes.insert(data.passes.begin(), dead);
    graph = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
    device->GetFramePipelineCache().Clear();
    DxProbe    probe(*device);
    const auto lease    = Begin();
    auto       compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    EXPECT_EQ(probe.graphicsPipelines, 1u);
    auto        plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto *native = static_cast<const D3D12CompiledFrame *>(plan.get());
    ASSERT_EQ(native->encoder->tasks.size(), 2u);
    EXPECT_EQ(native->encoder->tasks[0].logicalPass, 1u);
    EXPECT_EQ(native->encoder->tasks[1].logicalPass, 2u);
    const auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto result = Collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(result));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(result));
    EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    Complete();
}

TEST_F(D3D12FrameCompilerTest, ExportWithoutPassStillTransitionsImportedImage)
{
    auto              image = ImageOf();
    FrameGraphBuilder first;
    const auto        target = std::get<GraphImageHandle>(first.Import(image));
    FrameRasterPass   clear;
    clear.color = target;
    clear.clear = {0.f, 0.f, 1.f, 1.f};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(first.Raster(std::move(clear))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(first.Export(target)));
    Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(first.Freeze()));

    image.initialized = true;
    image.initial     = ImageLayout::TRANSFER_SRC;
    image.final       = ImageLayout::COLOR_ATTACHMENT;
    FrameGraphBuilder boundary;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(boundary.Export(std::get<GraphImageHandle>(boundary.Import(image)))));
    auto compiled = context->CompileFrame(Begin(), std::get<std::shared_ptr<const FrozenFrameGraph>>(boundary.Freeze()));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto        plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto *native = static_cast<const D3D12CompiledFrame *>(plan.get());
    ASSERT_EQ(native->encoder->tasks.size(), 1u);
    ASSERT_EQ(native->encoder->tasks[0].after.size(), 1u);
    EXPECT_EQ(native->encoder->tasks[0].after[0].Transition.StateBefore, D3D12_RESOURCE_STATE_COPY_SOURCE);
    EXPECT_EQ(native->encoder->tasks[0].after[0].Transition.StateAfter, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = Collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recording = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording)));
    Complete();

    image.initial = ImageLayout::COLOR_ATTACHMENT;
    image.final   = ImageLayout::TRANSFER_SRC;
    FrameGraphBuilder last;
    auto              buffer = Readback(last, std::get<GraphImageHandle>(last.Import(image)));
    const auto        req    = MakeBufferReadback(buffer, 256);
    const auto        rbs    = Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(last.Freeze()), {}, std::span{&req, 1});
    const auto        pixels = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 256; ++i)
        EXPECT_EQ(pixels[i], i % 4 >= 2 ? 255 : 0);
}

TEST_F(D3D12FrameCompilerTest, MsaaRgba16FloatResolveUsesActualFormatAndSplitsAliasedBarriers)
{
    FrameGraphBuilder builder;
    Image::Descriptor msaaDesc;
    msaaDesc.format  = PixelFormat::RGBA16_SFLOAT;
    msaaDesc.extent  = {4, 4, 1};
    msaaDesc.samples = SampleCount::X4;
    msaaDesc.usage   = ImageUsageFlagBit::RENDER_TARGET;
    const auto msaa  = std::get<GraphImageHandle>(builder.CreateTransient(msaaDesc));

    Image::Descriptor resolvedDesc;
    resolvedDesc.format = PixelFormat::RGBA16_SFLOAT;
    resolvedDesc.extent = {4, 4, 1};
    resolvedDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto resolved = std::get<GraphImageHandle>(builder.CreateTransient(resolvedDesc));

    FrameRasterPass pass;
    pass.color        = msaa;
    pass.load         = LoadOp::CLEAR;
    pass.store        = StoreOp::DONT_CARE;
    pass.clear        = {1.f, 0.5f, 0.25f, 1.f};
    pass.colorResolve = RasterColorResolve{resolved};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));

    constexpr uint64_t readbackSize = 4 * 4 * 8;
    auto               readback     = CreateBackendBuffer(*context, readbackSize, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_TO_CPU);
    ASSERT_TRUE(readback.IsValid());
    const auto dst =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    BufferImageCopyPass copy;
    copy.buffer             = dst;
    copy.image              = resolved;
    copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
    copy.region.imageExtent = {4, 4, 1};
    copy.region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(copy)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, readbackSize})));

    auto       graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const auto lease    = Begin();
    auto       compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto        plan         = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto *native       = static_cast<const D3D12CompiledFrame *>(plan.get());
    bool        foundResolve = false;
    for (const auto &task : native->encoder->tasks) {
        if (const auto *step = std::get_if<D3D12ColorResolveStep>(&task.operation)) {
            EXPECT_EQ(step->format, DXGI_FORMAT_R16G16B16A16_FLOAT);
            foundResolve = true;
        }
    }
    EXPECT_TRUE(foundResolve);
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = Collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const auto req      = MakeBufferReadback(readback, readbackSize);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));
    Complete();
    const auto bytes = ExtractReadback(context->ConsumeCompletedReadbacks());
    ASSERT_EQ(bytes.size(), readbackSize);
    std::array<uint16_t, 64> halfData{};
    std::memcpy(halfData.data(), bytes.data(), readbackSize);
    // FP16 encodings: 1.0=0x3C00, 0.5=0x3800, 0.25=0x3400.
    for (uint32_t px = 0; px < 16; ++px) {
        EXPECT_EQ(halfData[px * 4 + 0], 0x3C00u);
        EXPECT_EQ(halfData[px * 4 + 1], 0x3800u);
        EXPECT_EQ(halfData[px * 4 + 2], 0x3400u);
        EXPECT_EQ(halfData[px * 4 + 3], 0x3C00u);
    }
}

TEST_F(D3D12FrameCompilerTest, SameLeaseCancelAndRetryResetsWorkerPoolsAndTransientReuse)
{
    ResetContext(2, 2);
    auto [graph, readback] = Graph();
    const auto lease       = Begin();
    for (uint32_t retry = 0; retry < 6; ++retry) {
        auto compiled = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled)) << retry;
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched)) << retry;
        const auto ticket = std::get<EncodingTicket>(dispatched);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket))) << retry;
        auto collected = Collect(ticket);
        ASSERT_TRUE(std::holds_alternative<EncodingCancelled>(collected)) << retry;
    }
    const auto runFrame = [&](const BackendFrameSlot &activeLease, const std::shared_ptr<const FrozenFrameGraph> &activeGraph) {
        auto compiled = context->CompileFrame(activeLease, activeGraph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = Collect(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
        Complete();
    };
    runFrame(lease, graph);

    // Cross-frame transient reuse: Frame 1 elides Finish() and commits COPY_SOURCE; Frame 2 reuses it with zero barrier errors.
    auto buildTransientGraph = [&]() {
        FrameGraphBuilder builder;
        Image::Descriptor desc;
        desc.format    = PixelFormat::RGBA8_UNORM;
        desc.extent    = {4, 4, 1};
        desc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto img = std::get<GraphImageHandle>(builder.CreateTransient(desc));
        FrameRasterPass clear;
        clear.color = img;
        clear.clear = {0.f, 1.f, 0.f, 1.f};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(clear)));
        const auto outBuf = BufferOf(false, 4 * 4 * 4);
        EXPECT_TRUE(outBuf.IsValid());
        const auto dst =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, outBuf, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        BufferImageCopyPass copy;
        copy.buffer             = dst;
        copy.image              = img;
        copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.imageExtent = {4, 4, 1};
        copy.region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(copy)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 4 * 4 * 4})));
        return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    };
    runFrame(Begin(), buildTransientGraph());
    const auto reusesBefore = device->GetTransientPool().GetStats().reuses;
    runFrame(Begin(), buildTransientGraph());
    EXPECT_GT(device->GetTransientPool().GetStats().reuses, reusesBefore);
}

TEST_F(D3D12FrameCompilerTest, DontCareRasterThenPartialCopyPreservesRenderedPixels)
{
    FrameGraphBuilder builder;
    Image::Descriptor targetDesc;
    targetDesc.format = PixelFormat::RGBA8_UNORM;
    targetDesc.extent = {4, 4, 1};
    targetDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
    const auto target = std::get<GraphImageHandle>(builder.CreateTransient(targetDesc));

    const auto redShader = ShaderOf(false);
    ASSERT_TRUE(redShader.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, redShader)));
    FrameRasterPass render;
    render.color      = target;
    render.load       = LoadOp::DONT_CARE;
    render.store      = StoreOp::STORE;
    render.sideEffect = true;
    RasterDraw draw;
    draw.shader  = redShader;
    draw.command = {3, 1, 0, 0};
    render.draws.push_back(std::move(draw));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(render))));

    const auto patchBuf = BufferOf(true, 256);
    ASSERT_TRUE(patchBuf.IsValid());
    std::array<uint8_t, 256> patchBytes{};
    for (uint32_t i = 0; i < 4; ++i) {
        patchBytes[i * 4 + 0] = 0;
        patchBytes[i * 4 + 1] = 255;
        patchBytes[i * 4 + 2] = 0;
        patchBytes[i * 4 + 3] = 255;
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(patchBuf, 0, std::as_bytes(std::span{patchBytes}))));
    const auto src =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, patchBuf, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
    BufferImageCopyPass patchCopy;
    patchCopy.buffer             = src;
    patchCopy.image              = target;
    patchCopy.direction          = ImageCopyDirection::BUFFER_TO_IMAGE;
    patchCopy.region.imageOffset = {0, 0, 0};
    patchCopy.region.imageExtent = {2, 2, 1};
    patchCopy.region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(patchCopy)));

    const auto readback = BufferOf(false, 2 * 2 * 4);
    ASSERT_TRUE(readback.IsValid());
    const auto dst =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    BufferImageCopyPass readCopy;
    readCopy.buffer             = dst;
    readCopy.image              = target;
    readCopy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
    readCopy.region.imageOffset = {0, 0, 0};
    readCopy.region.imageExtent = {2, 2, 1};
    readCopy.region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(readCopy)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 2 * 2 * 4})));

    auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const auto req   = MakeBufferReadback(readback, 2 * 2 * 4);
    const auto rbs   = Execute(
        graph,
        [](const D3D12CompiledFrame &plan) {
            ASSERT_GE(plan.encoder->tasks.size(), 2u);
            // Pass 0 (DONT_CARE) discards once to initialize metadata; Pass 1 (partial copy) must NOT discard again.
            EXPECT_EQ(plan.encoder->tasks[0].initializeImages.size(), 1u);
            EXPECT_TRUE(plan.encoder->tasks[1].initializeImages.empty());
        },
        std::span{&req, 1});
    const auto pixels = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 16u);
    for (uint32_t px = 0; px < 4; ++px) {
        EXPECT_EQ(pixels[px * 4 + 0], 0u) << px;
        EXPECT_EQ(pixels[px * 4 + 1], 255u) << px;
        EXPECT_EQ(pixels[px * 4 + 2], 0u) << px;
        EXPECT_EQ(pixels[px * 4 + 3], 255u) << px;
    }
}

TEST_F(D3D12FrameCompilerTest, ComputePassAllowsParallelRasterEncoding)
{
    ResetContext(2, 2);
    const auto computeShdr = CompileGpuComputeShader(*context, kGpuComputeUniformSource, "CSMain");
    ASSERT_TRUE(computeShdr.IsValid());
    auto [computeGraph, computeReadback] = ComputeUniformGraph(*context, computeShdr, false);
    ASSERT_TRUE(computeGraph);
    ASSERT_TRUE(computeReadback.IsValid());

    auto data   = computeGraph->GetData();
    auto target = ImageOf();
    ASSERT_TRUE(target.image.IsValid());
    const uint32_t imageIndex = static_cast<uint32_t>(data.images.size());
    data.images.push_back(target);
    const auto rasterShader = ShaderOf(true);
    ASSERT_TRUE(rasterShader.IsValid());
    data.shaders.push_back(GraphShaderMetadata{rasterShader, context->GetShaderReflection(rasterShader)});
    FrameRasterPass raster;
    raster.color      = {computeGraph->GetId(), imageIndex};
    raster.sideEffect = true;
    for (uint32_t i = 0; i < 40; ++i) {
        RasterDraw draw;
        draw.shader  = rasterShader;
        draw.command = {3, 1, 0, i};
        raster.draws.push_back(std::move(draw));
    }
    data.passes.push_back(std::move(raster));
    const auto combined = std::make_shared<const FrozenFrameGraph>(computeGraph->GetId(), std::move(data));

    Execute(combined, [&](const D3D12CompiledFrame &plan) {
        EXPECT_FALSE(plan.coordinatorOnly);
        EXPECT_GE(plan.encoder->tasks.size(), 2u);
        EXPECT_GE(plan.encoder->batches.size(), 2u);
    });
}

TEST_F(D3D12FrameCompilerTest, SmallFrameUsesInlineFastPathAndEncodingWakeupFires)
{
    ResetContext(2, 2);
    {
        DxProbe probe(*device);
        auto [smallGraph, buffer] = Graph(false);
        Execute(std::move(smallGraph), [](const D3D12CompiledFrame &plan) { EXPECT_EQ(plan.encoder->batches.size(), 1u); });
        EXPECT_EQ(probe.begun, 1u);
        EXPECT_EQ(probe.threads.size(), 1u);
        EXPECT_TRUE(probe.threads.contains(probe.coordinator));
    }
    std::promise<void>   woken;
    auto                 wokenFuture = woken.get_future();
    std::atomic_uint32_t wakeupCount{0};
    context->SetWakeupCallback([&]() {
        if (wakeupCount.fetch_add(1, std::memory_order_relaxed) == 0)
            woken.set_value();
    });
    Finally clearWakeup{[&] {
        if (context)
            context->SetWakeupCallback({});
    }};
    auto [heavyGraph, buffer] = Graph(true);
    const auto ticket         = Dispatch(std::move(heavyGraph));
    ASSERT_EQ(wokenFuture.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(wakeupCount.load(), 1u);
    context->SetWakeupCallback({});
    auto collected = context->TryCollectEncode(ticket);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    Complete();
}

TEST_F(D3D12FrameCompilerTest, MrtMixedFormatsIndependentBlendsAndResolveSerialAndParallel)
{
    for (const uint32_t workers : {1u, 3u}) {
        SCOPED_TRACE(workers);
        ResetContext(workers, 2, 8);
        const auto mrt4Shader = CompileGpuGraphicsShader(*context, kGpuMrt4Source, "VSMain", "FSMrt4");
        const auto mrt2Shader = CompileGpuGraphicsShader(*context, kGpuMrt4Source, "VSMain", "FSMrt2");
        ASSERT_TRUE(mrt4Shader.IsValid() && mrt2Shader.IsValid());

        FrameGraphBuilder builder;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, mrt4Shader)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, mrt2Shader)));
        const auto makeRt = [&](PixelFormat fmt, SampleCount samples = SampleCount::X1) {
            Image::Descriptor d;
            d.format  = fmt;
            d.extent  = {8, 8, 1};
            d.samples = samples;
            d.usage   = samples == SampleCount::X1 ? (ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC)
                                                   : ImageUsageFlags(ImageUsageFlagBit::RENDER_TARGET);
            return std::get<GraphImageHandle>(builder.CreateTransient(d));
        };
        const auto rt0 = makeRt(PixelFormat::RGBA16_SFLOAT);
        const auto rt1 = makeRt(PixelFormat::R32_SFLOAT);
        const auto rt2 = makeRt(PixelFormat::RG16_SFLOAT);
        const auto rt3 = makeRt(PixelFormat::R8_UNORM);

        FrameRasterPass mrtPass;
        mrtPass.colors = {
            RasterColorAttachment{.image = rt0, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
            RasterColorAttachment{.image = rt1, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
            RasterColorAttachment{.image = rt2, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
            RasterColorAttachment{.image = rt3, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
        };
        BlendState additiveRed{};
        additiveRed.blendEn      = true;
        additiveRed.writeMask    = 0x1;
        additiveRed.srcColor     = BlendFactor::ONE;
        additiveRed.dstColor     = BlendFactor::ONE;
        additiveRed.colorBlendOp = BlendOp::ADD;
        BlendState replace{};
        for (uint32_t i = 0; i < 40; ++i) {
            RasterDraw draw;
            draw.shader      = mrt4Shader;
            draw.command     = {3, 1, 0, i};
            draw.blendStates = {additiveRed, replace, replace, replace};
            mrtPass.draws.push_back(std::move(draw));
        }
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(mrtPass))));

        const auto      msaa0 = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X4);
        const auto      msaa1 = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X4);
        const auto      res0  = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X1);
        const auto      res1  = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X1);
        FrameRasterPass msaaPass;
        msaaPass.colors = {
            RasterColorAttachment{.image = msaa0, .load = LoadOp::CLEAR, .store = StoreOp::DONT_CARE, .resolve = RasterColorResolve{res0}},
            RasterColorAttachment{.image = msaa1, .load = LoadOp::CLEAR, .store = StoreOp::DONT_CARE, .resolve = RasterColorResolve{res1}},
        };
        msaaPass.draws.push_back({mrt2Shader, {}, {3, 1, 0, 0}, {}});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(msaaPass))));

        const auto readOnePixel = [&](GraphImageHandle img, uint64_t bytes) {
            auto       buf = BufferOf(false, 512);
            const auto h =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, buf, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            BufferImageCopy region{};
            region.imageOffset     = {2, 2, 0};
            region.imageExtent     = {1, 1, 1};
            region.subRange.layers = 1;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
                builder.Copy(BufferImageCopyPass{h, img, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{h, 0, bytes})));
            return buf;
        };
        auto rb0   = readOnePixel(rt0, 8);
        auto rb1   = readOnePixel(rt1, 4);
        auto rb2   = readOnePixel(rt2, 4);
        auto rb3   = readOnePixel(rt3, 1);
        auto rbMs0 = readOnePixel(res0, 4);
        auto rbMs1 = readOnePixel(res1, 4);

        const std::array<ReadbackRequest, 6> reqs{
            MakeBufferReadback(rb0, 8, 0, 1),   MakeBufferReadback(rb1, 4, 0, 2),   MakeBufferReadback(rb2, 4, 0, 3),
            MakeBufferReadback(rb3, 1, 0, 4),   MakeBufferReadback(rbMs0, 4, 0, 5), MakeBufferReadback(rbMs1, 4, 0, 6),
        };
        auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        const auto rbs   = Execute(
            std::move(graph),
            [&](const D3D12CompiledFrame &plan) {
                EXPECT_FALSE(plan.coordinatorOnly);
                if (workers > 1)
                    EXPECT_GE(plan.encoder->batches.size(), 2u);
            },
            reqs);

        const auto p0 = ExtractReadback(rbs, 1);
        ASSERT_EQ(p0.size(), 8u);
        uint16_t h0[4]{};
        std::memcpy(h0, p0.data(), sizeof(h0));
        EXPECT_NEAR(HalfToFloat(h0[0]), 0.80f, 0.02f);
        EXPECT_NEAR(HalfToFloat(h0[1]), 0.0f, 0.001f);
        EXPECT_NEAR(HalfToFloat(h0[2]), 0.0f, 0.001f);
        EXPECT_NEAR(HalfToFloat(h0[3]), 0.0f, 0.001f);

        const auto p1 = ExtractReadback(rbs, 2);
        ASSERT_EQ(p1.size(), 4u);
        float v1 = 0.f;
        std::memcpy(&v1, p1.data(), sizeof(v1));
        EXPECT_NEAR(v1, 0.625f, 1e-4f);

        const auto p2 = ExtractReadback(rbs, 3);
        ASSERT_EQ(p2.size(), 4u);
        uint16_t h2[2]{};
        std::memcpy(h2, p2.data(), sizeof(h2));
        EXPECT_NEAR(HalfToFloat(h2[0]), 0.25f, 0.01f);
        EXPECT_NEAR(HalfToFloat(h2[1]), 0.75f, 0.01f);

        const auto p3 = ExtractReadback(rbs, 4);
        ASSERT_EQ(p3.size(), 1u);
        EXPECT_NEAR(float(p3[0]), 128.f, 2.f);

        const auto pm0 = ExtractReadback(rbs, 5);
        ASSERT_EQ(pm0.size(), 4u);
        EXPECT_EQ(pm0[0], 255u);
        EXPECT_EQ(pm0[1], 0u);
        EXPECT_EQ(pm0[2], 0u);

        const auto pm1 = ExtractReadback(rbs, 6);
        ASSERT_EQ(pm1.size(), 4u);
        EXPECT_EQ(pm1[0], 0u);
        EXPECT_EQ(pm1[1], 255u);
        EXPECT_EQ(pm1[2], 0u);
    }
}

TEST_F(D3D12FrameCompilerTest, ReadOnlyDepthCoSamplingAndClearImageSerialAndParallel)
{
    for (const uint32_t workers : {1u, 3u}) {
        SCOPED_TRACE(workers);
        ResetContext(workers, 2, 8);
        const auto eqShader  = CompileGpuGraphicsShader(*context, kGpuReadOnlyDepthSource, "VSMain", "PSMain");
        const auto farShader = CompileGpuGraphicsShader(*context, kGpuReadOnlyDepthSource, "VSFar", "PSMain");
        ASSERT_TRUE(eqShader.IsValid() && farShader.IsValid());
        const auto eqRefl  = context->GetShaderReflection(eqShader);
        const auto farRefl = context->GetShaderReflection(farShader);
        ASSERT_TRUE(eqRefl && farRefl);

        FrameGraphBuilder builder;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, eqShader)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, farShader)));
        Image::Descriptor depthDesc;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = {8, 8, 1};
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::SAMPLED;
        const auto depthImg = std::get<GraphImageHandle>(builder.CreateTransient(depthDesc));

        Image::Descriptor colorDesc;
        colorDesc.format    = PixelFormat::RGBA8_UNORM;
        colorDesc.extent    = {8, 8, 1};
        colorDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto colorImg = std::get<GraphImageHandle>(builder.CreateTransient(colorDesc));
        const auto deadImg  = std::get<GraphImageHandle>(builder.CreateTransient(colorDesc));

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = depthImg, .depth = 0.5f, .profileLabel = "test.clear.depth"})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = colorImg, .color = {0.f, 1.f, 0.f, 1.f}, .profileLabel = "test.clear.color"})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = deadImg, .color = {1.f, 1.f, 0.f, 1.f}})));

        FrameRasterPass pass;
        pass.color = colorImg;
        pass.load  = LoadOp::LOAD;
        pass.depth = RasterDepthAttachment{.image = depthImg, .load = LoadOp::LOAD, .store = StoreOp::STORE, .readOnly = true};
        for (uint32_t i = 0; i < 40; ++i) {
            RasterDraw draw;
            draw.shader  = eqShader;
            draw.command = {3, 1, 0, i};
            draw.depth   = {.test = true, .write = false, .compare = CompareOp::EQUAL};
            RasterBindingDraft bindings;
            bindings.images.push_back({0, 0, depthImg, {}});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *eqRefl, std::move(bindings))));
            pass.draws.push_back(std::move(draw));
        }
        {
            RasterDraw farDraw;
            farDraw.shader  = farShader;
            farDraw.command = {3, 1, 0, 40};
            farDraw.depth   = {.test = true, .write = false, .compare = CompareOp::LESS};
            RasterBindingDraft bindings;
            bindings.images.push_back({0, 0, depthImg, {}});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(farDraw, *farRefl, std::move(bindings))));
            pass.draws.push_back(std::move(farDraw));
        }
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));

        auto       readback = BufferOf(false, 512);
        const auto rbH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        BufferImageCopy region{};
        region.imageOffset     = {2, 2, 0};
        region.imageExtent     = {1, 1, 1};
        region.subRange.layers = 1;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{rbH, colorImg, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{rbH, 0, 4})));

        const auto req   = MakeBufferReadback(readback, 4);
        auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        const auto rbs   = Execute(
            std::move(graph),
            [&](const D3D12CompiledFrame &plan) {
                EXPECT_FALSE(plan.coordinatorOnly);
                if (workers > 1)
                    EXPECT_GE(plan.encoder->batches.size(), 2u);
            },
            std::span{&req, 1});

        const auto px = ExtractReadback(rbs);
        ASSERT_EQ(px.size(), 4u);
        EXPECT_NEAR(float(px[0]), 128.f, 2.f);
        EXPECT_EQ(px[1], 0u);
        EXPECT_NEAR(float(px[2]), 128.f, 2.f);
        EXPECT_EQ(px[3], 255u);
    }
}

TEST_F(D3D12FrameCompilerTest, CustomPassCoexistsWithParallelRasterBatches)
{
    ResetContext(3, 2, 16);
    const auto red   = ShaderOf(false);
    const auto green = ShaderOf(true);
    ASSERT_TRUE(red.IsValid() && green.IsValid());

    class NoOpCustomEncoder final : public FrameCustomPassEncoder {
    public:
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            return FrameOperationComplete{};
        }
    };

    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
    const auto      image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    FrameCustomPass custom;
    custom.name         = "dx12.custom.boundary";
    custom.profileLabel = "dx12.custom";
    custom.encoder      = std::make_shared<NoOpCustomEncoder>();
    custom.sideEffect   = true;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom(std::move(custom))));

    FrameRasterPass raster;
    raster.color        = image;
    raster.profileLabel = "dx12.parallel.raster";
    for (uint32_t i = 0; i < 65; ++i)
        raster.draws.push_back({i == 64 ? green : red, {}, {3, 1, 0, i}, {}});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
    auto readback = Readback(builder, image);
    auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());

    const auto lease    = Begin();
    auto       compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto  plan    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto &d3dPlan = static_cast<const D3D12CompiledFrame &>(*plan);
    EXPECT_FALSE(d3dPlan.coordinatorOnly);
    ASSERT_GE(d3dPlan.encoder->batches.size(), 3u);
    uint32_t coordBatches    = 0;
    uint32_t parallelBatches = 0;
    for (const auto &batch : d3dPlan.encoder->batches) {
        if (batch.coordinatorOnly)
            ++coordBatches;
        else
            ++parallelBatches;
    }
    EXPECT_GE(coordBatches, 1u);
    EXPECT_GE(parallelBatches, 2u);

    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto collect = [&](EncodingTicket ticket) -> FrameCollectResult {
        const auto start    = std::chrono::steady_clock::now();
        const auto deadline = start + 5s;
        auto       result   = context->TryCollectEncode(ticket);
        while (std::holds_alternative<FramePending>(result) && std::chrono::steady_clock::now() < deadline) {
            gputest::PollWait(start);
            result = context->TryCollectEncode(ticket);
        }
        return result;
    };
    auto collected = collect(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const auto req      = MakeBufferReadback(readback, 256);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));
    std::array<FrameCompletion, 1> completions;
    {
        const auto start    = std::chrono::steady_clock::now();
        const auto deadline = start + 5s;
        size_t     got      = 0;
        while (!got && std::chrono::steady_clock::now() < deadline) {
            got = context->PollCompletedFrames(completions);
            if (!got)
                gputest::PollWait(start);
        }
        ASSERT_EQ(got, 1u);
    }
    ASSERT_EQ(completions[0].status, FrameCompletionStatus::COMPLETE);
    EXPECT_GE(completions[0].telemetry.encodeBatches, 3u);
    EXPECT_FALSE(completions[0].telemetry.encodeSerialFallback);
    EXPECT_EQ(completions[0].telemetry.customPasses, 1u);
    EXPECT_EQ(completions[0].telemetry.rasterPasses, 1u);
    EXPECT_EQ(completions[0].telemetry.drawCalls, 65u);

    const auto px = ExtractReadback(context->ConsumeCompletedReadbacks());
    ASSERT_EQ(px.size(), 256u);
    EXPECT_EQ(px[0], 0u);
    EXPECT_EQ(px[1], 255u);
    EXPECT_EQ(px[2], 0u);
    EXPECT_EQ(px[3], 255u);
}

TEST_F(D3D12FrameCompilerTest, DynamicGpuProfilingToggleAndAllPassTypesTelemetry)
{
    ResetContext(2, 2, 8, 256, /*gpuProfiling=*/false);
    EXPECT_FALSE(context->IsGpuProfilingEnabled());

    const auto computeShader = ComputeShaderOf();
    const auto drawShader    = ShaderOf(true);
    ASSERT_TRUE(computeShader.IsValid() && drawShader.IsValid());

    class NoOpCustomEncoder final : public FrameCustomPassEncoder {
    public:
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            return FrameOperationComplete{};
        }
    };

    const auto buildAllPasses = [&]() {
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, drawShader)));
        auto       dstBuf = StorageBufferOf();
        auto       bufRb  = BufferOf(false, 256);
        auto       rbBuf  = BufferOf(false, 256);
        const auto storH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, dstBuf, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        const auto bufRbH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, bufRb, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto rbH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, rbBuf, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto imgH = std::get<GraphImageHandle>(builder.Import(ImageOf()));

        ClearImagePass clearPass;
        clearPass.image        = imgH;
        clearPass.color        = ClearValue{0.f, 0.f, 1.f, 1.f};
        clearPass.profileLabel = "prof.clear";
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.ClearImage(clearPass)));

        FrameComputePass comp;
        comp.shader       = computeShader;
        comp.dispatch     = CmdDispatch{4, 1, 1};
        comp.profileLabel = "prof.compute";
        ComputeBindingDraft cb;
        cb.buffers.push_back({0, 0, {storH, 0, 64}, 0, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(comp, std::move(cb))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(comp))));

        BufferCopyPass bufCopy{storH, bufRbH, 0, 0, 64};
        bufCopy.profileLabel = "prof.bufcopy";
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(bufCopy)));

        FrameRasterPass raster;
        raster.color        = imgH;
        raster.load         = LoadOp::LOAD;
        raster.profileLabel = "prof.raster";
        raster.draws.push_back({drawShader, {}, {3, 1, 0, 0}, {}});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));

        FrameCustomPass custom;
        custom.name         = "custom.noop";
        custom.profileLabel = "prof.custom";
        custom.encoder      = std::make_shared<NoOpCustomEncoder>();
        custom.sideEffect   = true;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom(std::move(custom))));

        BufferImageCopy region{};
        region.subRange.layers = 1;
        region.imageExtent     = {8, 8, 1};
        BufferImageCopyPass imgCopy{rbH, imgH, region, ImageCopyDirection::IMAGE_TO_BUFFER};
        imgCopy.profileLabel = "prof.imgcopy";
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(imgCopy)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{bufRbH, 0, 64})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{rbH, 0, 256})));
        return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    };

    const auto run = [&](const std::shared_ptr<const FrozenFrameGraph> &graph) -> FrameCompletion {
        const auto lease    = Begin();
        auto       compiled = context->CompileFrame(lease, graph);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
            << (std::holds_alternative<FrameError>(compiled) ? std::get<FrameError>(compiled).message : "no-work");
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
            return {};
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, pool.get());
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        const auto start     = std::chrono::steady_clock::now();
        const auto deadline  = start + 5s;
        auto       collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
            gputest::PollWait(start);
            collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        }
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
        std::array<FrameCompletion, 1> completed;
        const auto                     pollStart = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() < deadline) {
            if (context->PollCompletedFrames(completed))
                return completed[0];
            gputest::PollWait(pollStart);
        }
        ADD_FAILURE() << "Completion timed out";
        return {};
    };

    const auto off1 = run(buildAllPasses());
    ASSERT_EQ(off1.status, FrameCompletionStatus::COMPLETE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(off1.gpuProfile));

    ASSERT_TRUE(context->SetGpuProfilingEnabled(true));
    EXPECT_TRUE(context->IsGpuProfilingEnabled());
    const auto on = run(buildAllPasses());
    ASSERT_EQ(on.status, FrameCompletionStatus::COMPLETE);
    const auto *profile = std::get_if<FrameGpuProfile>(&on.gpuProfile);
    ASSERT_NE(profile, nullptr);
    EXPECT_TRUE(std::isfinite(profile->totalMilliseconds));
    EXPECT_GE(profile->totalMilliseconds, 0.0);
    for (const char *expectedLabel : {"prof.clear", "prof.bufcopy", "prof.compute", "prof.raster", "prof.custom", "prof.imgcopy"}) {
        const auto found = std::ranges::find_if(profile->intervals, [&](const auto &i) { return i.label == expectedLabel; });
        ASSERT_NE(found, profile->intervals.end()) << "Missing GPU interval: " << expectedLabel;
        EXPECT_TRUE(std::isfinite(found->milliseconds));
        EXPECT_GE(found->milliseconds, 0.0);
    }
    EXPECT_EQ(on.telemetry.rasterPasses, 1u);
    EXPECT_EQ(on.telemetry.computePasses, 1u);
    EXPECT_EQ(on.telemetry.copyPasses, 2u);
    EXPECT_EQ(on.telemetry.clearPasses, 1u);
    EXPECT_EQ(on.telemetry.customPasses, 1u);
    EXPECT_GT(on.telemetry.barriers, 0u);
    EXPECT_GT(on.telemetry.psoHits + on.telemetry.psoMisses, 0u);

    ASSERT_TRUE(context->SetGpuProfilingEnabled(false));
    EXPECT_FALSE(context->IsGpuProfilingEnabled());
    const auto off2 = run(buildAllPasses());
    ASSERT_EQ(off2.status, FrameCompletionStatus::COMPLETE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(off2.gpuProfile));
}
