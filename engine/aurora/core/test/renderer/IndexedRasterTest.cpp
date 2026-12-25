//
// Created on 2026/10/16.
//

#include "GpuTestSupport.h"

#include "HostSceneFixture.h"
#include "ShaderSourcesFixture.h"
#include "SkinningBatch.h"
#include "graph/FrameComposer.h"
#include <aurora/rdg/FrameBindings.h>
#include <aurora/renderer/PassResourceBindings.h>

#include "graph/FrameGraphBuilder.h"
#include "prepare/PreparedScene.h"
#include "resource/RenderResourceManager.h"
#include "RenderThreadSystem.h"
#include <aurora/pipeline/MaterialBindingCache.h>
#include <aurora/pipeline/SceneDynamicBatchUploader.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <D3D12Device.h>
#include <VulkanInstance.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <common/FrameTransientPool.h>
#include <d3d12sdklayers.h>

namespace {
    HRESULT (*depthClose)(ID3D12GraphicsCommandList *) = nullptr;
    uint32_t depthCloseCalls                           = 0;
    HRESULT  FailSecondDepthClose(ID3D12GraphicsCommandList *command)
    {
        return ++depthCloseCalls == 2 ? E_FAIL : depthClose(command);
    }
    struct Probe {
        std::shared_ptr<const FrozenFrameGraph> graph;
        BufferHandle                            readback;
        uint64_t                                readbackSize = 256;
    };
    struct PipelineProbe {
        explicit PipelineProbe(Device &device)
        {
            active = this;
            if (device.GetAPI() == API::VULKAN) {
                vk                            = &const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice &>(device).GetDeviceFn());
                savedVk                       = *vk;
                vk->vkCreateGraphicsPipelines = CreateVk;
                vk->vkUpdateDescriptorSets    = UpdateVk;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                if (vk->vkWriteResourceDescriptorsEXT) {
                    vk->vkWriteResourceDescriptorsEXT = WriteHeapVk;
                }
#endif
            } else {
                dx                         = &const_cast<D3D12Functions &>(static_cast<D3D12Device &>(device).GetFunctions());
                savedDx                    = *dx;
                dx->createGraphicsPipeline = CreateDx;
            }
        }
        ~PipelineProbe()
        {
            if (vk)
                *vk = savedVk;
            if (dx)
                *dx = savedDx;
            active = nullptr;
        }
        static VkResult VKAPI_PTR CreateVk(VkDevice                            device,
                                           VkPipelineCache                     cache,
                                           uint32_t                            count,
                                           const VkGraphicsPipelineCreateInfo *info,
                                           const VkAllocationCallbacks        *allocator,
                                           VkPipeline                         *out)
        {
            active->pipelines += count;
            if (active->frozen)
                ++active->lateWrites;
            return active->savedVk.vkCreateGraphicsPipelines(device, cache, count, info, allocator, out);
        }
        static void VKAPI_PTR
        UpdateVk(VkDevice device, uint32_t count, const VkWriteDescriptorSet *writes, uint32_t copies, const VkCopyDescriptorSet *copy)
        {
            active->descriptors += count;
            if (active->frozen)
                ++active->lateWrites;
            active->savedVk.vkUpdateDescriptorSets(device, count, writes, copies, copy);
        }
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        static VkResult VKAPI_PTR WriteHeapVk(VkDevice                           device,
                                              uint32_t                           resourceCount,
                                              const VkResourceDescriptorInfoEXT *resources,
                                              const VkHostAddressRangeEXT       *descriptors)
        {
            active->descriptors += resourceCount;
            if (active->frozen)
                ++active->lateWrites;
            return active->savedVk.vkWriteResourceDescriptorsEXT(device, resourceCount, resources, descriptors);
        }
#endif
        static HRESULT CreateDx(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, ID3D12PipelineState **out)
        {
            ++active->pipelines;
            if (active->frozen)
                ++active->lateWrites;
            return active->savedDx.createGraphicsPipeline(device, desc, out);
        }
        inline static PipelineProbe *active = nullptr;
        std::atomic_uint             pipelines{0}, descriptors{0}, lateWrites{0};
        std::atomic_bool             frozen{false};
        VulkanDeviceFunctions       *vk = nullptr;
        VulkanDeviceFunctions        savedVk{};
        D3D12Functions              *dx = nullptr;
        D3D12Functions               savedDx;
    };
    class IndexedRaster : public testing::TestWithParam<uint32_t> {
    protected:
        void SetUp() override
        {
            device = gputest::AcquireSharedDevice(GetParam() == 2 ? API::DX12 : API::VULKAN, GetParam() != 1);
            ASSERT_TRUE(device);
            if (GetParam() == 2) {
                ASSERT_TRUE(SUCCEEDED(static_cast<D3D12Device *>(device)->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&debug))));
                debug->ClearStoredMessages();
            }
            workerCount = 3;
            ResetContext();
        }
        void TearDown() override
        {
            ShutdownResources();
            context.reset();
            pool.reset();
            shaders = {};
            debug.Reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        void ShutdownResources()
        {
            ownedMeshes.clear();
            if (resourceHost) {
                resourceHost->Close();
                resourceHost.reset();
            }
            if (resourceManager) {
                resourceManager->Shutdown();
                resourceManager.reset();
            }
            resourceThreads.reset();
        }
        void ResetContext()
        {
            ShutdownResources();
            context.reset();
            pool.reset();
            if (workerCount > 1)
                pool = std::make_unique<ThreadPool>(workerCount);
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
            shaders[0] = ShaderOf(false);
            shaders[1] = ShaderOf(true);
            ASSERT_TRUE(shaders[0].IsValid() && shaders[1].IsValid());
        }
        void InitResourceManager()
        {
            ShutdownResources();
            auto threads = RenderThreadSystem::Create({.frameWorkers = 1, .backgroundWorkers = 1});
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(threads));
            resourceThreads = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(threads));
            auto created    = RenderResourceManager::Create(*context, *resourceThreads, retirementQueue);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(created));
            resourceManager = std::move(std::get<std::unique_ptr<RenderResourceManager>>(created));
            resourceHost    = RenderResourceHost::Create();
            resourceManager->SetResourceHost(resourceHost);
        }
        ShaderHandle ShaderOf(bool alternate)
        {
            const auto source = std::string(alternate ? "#define MATERIAL_BINDING 1\n" : "#define MATERIAL_BINDING 0\n") + kGpuIndexedSource;
            return CompileGpuGraphicsShader(*context, source, "VSMain", "FSMain", {{0, 0}, {2, 0}});
        }
        BackendFrameSlot Begin()
        {
            auto result = context->BeginFrameSlot();
            EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(result));
            auto *lease = std::get_if<BackendFrameSlot>(&result);
            return lease ? *lease : BackendFrameSlot{};
        }
        GraphBufferHandle Import(FrameGraphBuilder &builder, BufferHandle buffer, CopyBufferState state, bool initialized)
        {
            auto result = ImportBackendBuffer(builder, *context, buffer, state, state, initialized);
            EXPECT_TRUE(std::holds_alternative<GraphBufferHandle>(result));
            auto *handle = std::get_if<GraphBufferHandle>(&result);
            return handle ? *handle : GraphBufferHandle{};
        }
        BackendUploadSlice Uniform(const BackendFrameSlot &lease, std::array<float, 4> values)
        {
            auto result = WriteUploadSlice(*context, lease, std::as_bytes(std::span{values}), 256);
            EXPECT_TRUE(std::holds_alternative<BackendUploadSlice>(result));
            auto *slice = std::get_if<BackendUploadSlice>(&result);
            return slice ? *slice : BackendUploadSlice{};
        }
        GraphImageHandle ImageOf(FrameGraphBuilder &builder, bool depth)
        {
            FrameGraphImage image;
            image.descriptor.format = depth ? PixelFormat::D32 : PixelFormat::RGBA8_UNORM;
            image.descriptor.extent = {8, 8, 1};
            image.descriptor.usage =
                depth ? ImageUsageFlags(ImageUsageFlagBit::DEPTH_STENCIL) : ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
            image.final = depth ? ImageLayout::DEPTH_STENCIL_ATTACHMENT : ImageLayout::TRANSFER_SRC;
            image.image = CreateBackendImage(*context, image.descriptor);
            EXPECT_TRUE(image.image.IsValid());
            auto result = builder.Import(std::move(image));
            EXPECT_TRUE(std::holds_alternative<GraphImageHandle>(result));
            auto *handle = std::get_if<GraphImageHandle>(&result);
            return handle ? *handle : GraphImageHandle{};
        }
        Probe MakeGraph(const BackendFrameSlot &lease, IndexType type = IndexType::U16, uint32_t count = 70, bool split = false)
        {
            Probe             result;
            FrameGraphBuilder builder;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shaders[0])));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shaders[1])));
            std::vector<uint8_t> geometry(128);
            const float          positions[] = {-1, -1, -1, 3, 3, -1};
            const float          colors[]    = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
            const uint16_t       indices16[] = {99, 0, 1, 2};
            const uint32_t       indices32[] = {99, 0, 1, 2};
            std::memcpy(geometry.data(), positions, sizeof(positions));
            std::memcpy(geometry.data() + 32, colors, sizeof(colors));
            std::memcpy(geometry.data() + 80, indices16, sizeof(indices16));
            std::memcpy(geometry.data() + 96, indices32, sizeof(indices32));
            auto  written = WriteUploadSlice(*context, lease, std::as_bytes(std::span{geometry}), 4);
            auto &slice   = std::get<BackendUploadSlice>(written);
            auto  source  = Import(builder, slice.buffer, CopyBufferState::HOST_WRITE, true);
            auto  meshBuf = CreateBackendBuffer(*context, geometry.size(),
                                                BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX);
            auto  mesh    = Import(builder, meshBuf, CopyBufferState::COMMON, false);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, mesh, slice.offset, 0, geometry.size()})));
            const auto      left     = Uniform(lease, {0, 0, .2f, 0});
            const auto      right    = Uniform(lease, {0, 0, .6f, 0});
            const auto      middle   = Uniform(lease, {0, 0, .4f, 0});
            const auto      distant  = Uniform(lease, {0, 0, .9f, 0});
            const auto      red      = Uniform(lease, {1, 0, 0, 1});
            const auto      green    = Uniform(lease, {0, 1, 0, 1});
            const auto      blue     = Uniform(lease, {0, 0, 1, 1});
            const auto      scale    = Uniform(lease, {1, 1, 0, 0});
            const auto      uniforms = Import(builder, left.buffer, CopyBufferState::HOST_WRITE, true);
            FrameRasterPass pass;
            pass.color       = ImageOf(builder, false);
            pass.depth       = RasterDepthAttachment{ImageOf(builder, true)};
            const auto color = pass.color;
            for (uint32_t i = 0; i < count; ++i) {
                const bool  alternate = i % 2;
                const auto &view      = i == 0 ? left : i == 1 ? right : i == 2 ? middle : distant;
                const auto &tint      = i == 0 ? red : i == 1 ? green : blue;
                RasterDraw  draw;
                draw.shader     = shaders[alternate];
                draw.vertices   = {{{mesh, 0, 24}, 8}, {{mesh, 32, 48}, 16}};
                draw.attributes = {{0, 0, 0, Format::F_RG32, "POSITION", 0}, {1, 1, 0, Format::F_RGBA32, "COLOR", 0}};
                draw.indexed =
                    RasterIndexedDraw{{mesh, type == IndexType::U16 ? 80u : 96u, type == IndexType::U16 ? 8u : 16u}, type, {3, 1, 1, 0, 0}};
                RasterBindingDraft bindings;
                bindings.uniforms = {{2, 0, {uniforms, 0, scale.size}, static_cast<uint32_t>(scale.offset)},
                                     {0, 0, {uniforms, 0, view.size}, static_cast<uint32_t>(view.offset)},
                                     {1, alternate ? 1u : 0u, {uniforms, tint.offset, tint.size}, 0}};
                draw.depth        = {true, true, CompareOp::LESS};
                if (i < 2)
                    draw.scissor = {{static_cast<int32_t>(i * 4), 0}, {4, 8}};
                if (split && i == 2) {
                    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(pass)));
                    pass.draws.clear();
                    pass.load        = LoadOp::LOAD;
                    pass.depth->load = LoadOp::LOAD;
                }
                const auto refl = context->GetShaderReflection(draw.shader);
                EXPECT_TRUE(refl != nullptr);
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(bindings))));
                pass.draws.push_back(std::move(draw));
            }
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
            const auto readbackMem = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
            result.readbackSize    = 8 * 8 * 4;
            result.readback        = CreateBackendBuffer(*context, result.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
            const auto      output = Import(builder, result.readback, CopyBufferState::HOST_READ, false);
            BufferImageCopy region;
            region.imageExtent = {8, 8, 1};
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({output, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({output, 0, result.readbackSize})));
            result.graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
            return result;
        }
        std::unique_ptr<RecordedFrame> Record(const BackendFrameSlot &lease, const Probe &probe)
        {
            auto  compiled = context->CompileFrame(lease, probe.graph);
            auto *plan     = std::get_if<std::unique_ptr<BackendCompiledFrame>>(&compiled);
            if (!plan) {
                if (auto *error = std::get_if<FrameError>(&compiled))
                    ADD_FAILURE() << static_cast<int>(error->code) << " " << error->message << " " << error->cause.nativeCode;
                return {};
            }
            EXPECT_TRUE(std::holds_alternative<FrameError>(context->AllocateFrameUpload(lease, 6, 256)));
            if (afterCompile)
                afterCompile();
            auto dispatch = context->DispatchEncode(*plan, pool.get());
            EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatch));
            if (!std::holds_alternative<EncodingTicket>(dispatch))
                return {};
            const auto ticket    = std::get<EncodingTicket>(dispatch);
            auto       collected = context->TryCollectEncode(ticket);
            const auto start     = std::chrono::steady_clock::now();
            const auto deadline  = start + 5s;
            while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
                gputest::PollWait(start);
                collected = context->TryCollectEncode(ticket);
            }
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto *recorded = std::get_if<std::unique_ptr<RecordedFrame>>(&collected);
            return recorded ? std::move(*recorded) : nullptr;
        }
        FrameSubmitResult SubmitWithReadback(std::unique_ptr<RecordedFrame> &recording, const Probe &probe, uint64_t requestId = 1)
        {
            const std::array<ReadbackRequest, 1> readbacks{MakeBufferReadback(probe.readback, probe.readbackSize, 0, requestId)};
            return context->SubmitFrame(recording, {}, readbacks);
        }
        void Complete(uint32_t expected)
        {
            device->GetQueue(QueueType::GRAPHICS)->WaitIdle();
            std::array<FrameCompletion, 4> completed;
            const auto                     count = context->PollCompletedFrames(completed);
            ASSERT_EQ(count, expected);
            for (uint32_t i = 0; i < count; ++i)
                EXPECT_EQ(completed[i].status, FrameCompletionStatus::COMPLETE);
        }
        void CheckPixels(std::span<const uint8_t> bytes, bool blueRight = true)
        {
            ASSERT_GE(bytes.size(), 256u);
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 8; ++x) {
                    const uint32_t offset = (y * 8 + x) * 4;
                    EXPECT_EQ(bytes[offset], x < 4 ? 255 : 0) << x << "," << y;
                    EXPECT_EQ(bytes[offset + 1], x >= 4 && !blueRight ? 255 : 0);
                    EXPECT_EQ(bytes[offset + 2], x >= 4 && blueRight ? 255 : 0);
                    EXPECT_EQ(bytes[offset + 3], 255);
                }
        }
        void Pixels(bool blueRight = true, uint64_t requestId = 1)
        {
            const auto bytes = TakeReadbackBytes(*context, requestId);
            CheckPixels(bytes, blueRight);
        }
        Device                           *device      = nullptr;
        RenderBackendInit                 info;
        uint32_t                          workerCount = 3;
        std::unique_ptr<ThreadPool>       pool;
        std::unique_ptr<IRenderBackend>   context;
        std::array<ShaderHandle, 2>       shaders;
        ComPtr<ID3D12InfoQueue>                debug;
        SerialRetirementQueue                  retirementQueue;
        std::unique_ptr<RenderThreadSystem>    resourceThreads;
        std::unique_ptr<RenderResourceManager> resourceManager;
        std::shared_ptr<RenderResourceHost>    resourceHost;
        std::vector<RenderMesh>                ownedMeshes;
        std::function<void()>                  afterCompile;
    };
} // namespace

TEST_P(IndexedRaster, MultiStreamIndexTypesAndViewsMatchSerialAndParallel)
{
    for (auto workers : {1u, 3u}) {
        workerCount = workers;
        ResetContext();
        std::array<Probe, 2> probes;
        for (uint32_t i = 0; i < probes.size(); ++i) {
            const auto lease = Begin();
            probes[i]        = MakeGraph(lease, i ? IndexType::U32 : IndexType::U16);
            auto analyzed    = AnalyzeFrameGraph(*probes[i].graph);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
            EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses.size(), 3u);
            auto recording = Record(lease, probes[i]);
            ASSERT_TRUE(recording);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probes[i], i + 1)));
        }
        Complete(2);
        const auto readbacks = context->ConsumeCompletedReadbacks();
        ASSERT_EQ(readbacks.size(), 2u);
        for (const auto &rb : readbacks) {
            EXPECT_TRUE(rb.succeeded);
            CheckPixels(rb.payload);
        }
    }
}

TEST_P(IndexedRaster, PipelineCacheReusesAcrossFramesAndSeparatesStateAndEpoch)
{
    PipelineProbe native(*device);
    for (uint32_t frame = 0; frame < 4; ++frame) {
        if (frame == 3) {
            ResetContext();
        }
        native.frozen    = false;
        const auto lease = Begin();
        auto       probe = MakeGraph(lease);
        if (frame == 2) {
            auto data                                                        = probe.graph->GetData();
            std::get<FrameRasterPass>(data.passes[1]).draws[0].depth.compare = CompareOp::LESS_OR_EQUAL;
            probe.graph = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
        }
        afterCompile   = [&] { native.frozen = true; };
        auto recording = Record(lease, probe);
        ASSERT_TRUE(recording);
        EXPECT_EQ(native.pipelines.load(), frame < 2 ? 2u : frame == 2 ? 3u : 5u);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
        Complete(1);
        Pixels();
        EXPECT_EQ(native.lateWrites.load(), 0u);
    }
}

TEST_P(IndexedRaster, DepthLoadAcrossScopesPreservesOcclusion)
{
    const auto lease     = Begin();
    auto       probe     = MakeGraph(lease, IndexType::U16, 70, true);
    auto       recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels();
}

TEST_P(IndexedRaster, DepthResolveMinMaxPreserveSelectedCellAndDiscardedSource)
{
    info.inflightFrames = 1;
    std::array<std::vector<uint8_t>, 2> serialPixels;
    uint32_t                            supported = 0;
    for (auto samples : {SampleCount::X2, SampleCount::X4, SampleCount::X8}) {
        for (auto workers : {1u, 3u}) {
            workerCount = workers;
            ResetContext();
            std::array<uint32_t, 2> passed{};
            for (uint32_t mode = 0; mode < 2; ++mode) {
                SCOPED_TRACE(::testing::Message() << "samples=" << static_cast<uint32_t>(samples) << " workers=" << workers << " mode=" << mode);
                auto       lease    = Begin();
                auto       probe    = MakeGraph(lease, IndexType::U16, 3);
                const auto partial  = Uniform(lease, {.4f, 4.f, 0, 0});
                auto       data     = probe.graph->GetData();
                auto       original = std::get<FrameRasterPass>(data.passes[1]);
                auto       addImage = [&](bool depth, SampleCount count, bool target) {
                    FrameGraphImage image;
                    image.transient              = true;
                    image.descriptor.format      = depth ? PixelFormat::D32 : PixelFormat::RGBA8_UNORM;
                    image.descriptor.extent      = target ? Extent3D{16, 16, 1} : Extent3D{8, 8, 1};
                    image.descriptor.mipLevels   = target ? 2 : 1;
                    image.descriptor.arrayLayers = workers;
                    image.descriptor.samples     = count;
                    image.descriptor.usage =
                        depth ? ImageUsageFlags(ImageUsageFlagBit::DEPTH_STENCIL) : ImageUsageFlags(ImageUsageFlagBit::RENDER_TARGET);
                    image.final = ImageLayout::GENERAL;
                    GraphImageHandle handle{probe.graph->GetId(), static_cast<uint32_t>(data.images.size())};
                    data.images.push_back(std::move(image));
                    return handle;
                };
                FrameRasterPass source = original;
                source.color           = addImage(false, samples, false);
                source.colorView       = {0, workers - 1};
                source.depth           = RasterDepthAttachment{addImage(true, samples, false)};
                source.depth->view     = {0, workers - 1};
                source.depth->store    = mode ? StoreOp::STORE : StoreOp::DONT_CARE;
                const auto resolved    = addImage(true, SampleCount::X1, true);
                source.colorResolve    = RasterColorResolve{addImage(false, SampleCount::X1, true), {1, workers - 1}};
                source.depth->resolve  = RasterDepthResolve{resolved, {1, workers - 1}, mode ? DepthResolveMode::MAXIMUM : DepthResolveMode::MINIMUM};
                source.draws.resize(1);
                source.draws[0].scissor              = {};
                source.draws[0].groups[2].bufferUses = {{0, static_cast<uint32_t>(partial.offset)}};
                source.draws.resize(70, source.draws[0]);
                FrameRasterPass poison = original;
                poison.draws.clear();
                poison.depth            = RasterDepthAttachment{resolved};
                poison.depth->view      = {1, 0};
                poison.depth->clear     = 0;
                poison.sideEffect       = true;
                FrameRasterPass consume = original;
                consume.depth           = RasterDepthAttachment{resolved, LoadOp::LOAD};
                consume.depth->view     = {1, workers - 1};
                consume.draws           = {original.draws[2]};
                auto clear              = source;
                if (workers == 3) {
                    clear.draws.clear();
                    clear.colorResolve.reset();
                    clear.depth->resolve.reset();
                    clear.depth->store = StoreOp::STORE;
                    source.load        = LoadOp::LOAD;
                    source.depth->load = LoadOp::LOAD;
                }
                data.passes[1] = source;
                data.passes.insert(data.passes.begin() + 2, consume);
                if (workers == 3) {
                    data.passes.insert(data.passes.begin() + 2, poison);
                    data.passes.insert(data.passes.begin() + 1, std::move(clear));
                }
                probe.graph = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
                if (samples == SampleCount::X2 && workers == 1 && mode == 0) {
                    for (uint32_t fault = 0; fault < 7; ++fault) {
                        auto  invalid = probe.graph->GetData();
                        auto &depth   = *std::get<FrameRasterPass>(invalid.passes[1]).depth;
                        auto &target  = invalid.images[depth.resolve->image.index].descriptor;
                        switch (fault) {
                        case 0: depth.resolve->mode = DepthResolveMode::UNDEFINED; break;
                        case 1: depth.resolve->image = depth.image; break;
                        case 2: depth.load = LoadOp::DONT_CARE; break;
                        case 3: target.format = PixelFormat::RGBA8_UNORM; break;
                        case 4: target.extent.width = 32; break;
                        case 5: depth.resolve->view.mip = 2; break;
                        case 6: depth.resolve->image.graph++; break;
                        }
                        EXPECT_TRUE(
                            std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(probe.graph->GetId(), std::move(invalid)))));
                    }
                    if (GetParam() == 2) {
                        auto      &native = *static_cast<D3D12Device *>(device);
                        auto      &fn     = const_cast<D3D12Functions &>(native.GetFunctions());
                        const auto saved  = fn;
                        const auto before = native.GetTransientPool().GetStats().allocations;
                        fn.options2       = [](ID3D12Device *, D3D12_FEATURE_DATA_D3D12_OPTIONS2 *out) -> HRESULT {
                            *out = {};
                            return S_OK;
                        };
                        auto unsupported = context->CompileFrame(lease, probe.graph);
                        fn               = saved;
                        ASSERT_TRUE(std::holds_alternative<FrameError>(unsupported));
                        EXPECT_EQ(std::get<FrameError>(unsupported).code, FrameErrorCode::UNSUPPORTED);
                        fn.options2 = [](ID3D12Device *, D3D12_FEATURE_DATA_D3D12_OPTIONS2 *) -> HRESULT { return E_OUTOFMEMORY; };
                        auto failed = context->CompileFrame(lease, probe.graph);
                        fn          = saved;
                        ASSERT_TRUE(std::holds_alternative<FrameError>(failed));
                        EXPECT_EQ(std::get<FrameError>(failed).cause.nativeCode, static_cast<int64_t>(E_OUTOFMEMORY));
                        fn.options2 = [](ID3D12Device *, D3D12_FEATURE_DATA_D3D12_OPTIONS2 *out) -> HRESULT {
                            *out                                 = {};
                            out->ProgrammableSamplePositionsTier = D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_1;
                            return S_OK;
                        };
                        fn.createList1 = [](ID3D12Device *, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator *,
                                            ID3D12GraphicsCommandList1 **) -> HRESULT { return E_NOINTERFACE; };
                        unsupported    = context->CompileFrame(lease, probe.graph);
                        fn             = saved;
                        ASSERT_TRUE(std::holds_alternative<FrameError>(unsupported));
                        EXPECT_EQ(std::get<FrameError>(unsupported).code, FrameErrorCode::UNSUPPORTED);
                        EXPECT_EQ(native.GetTransientPool().GetStats().allocations, before);
                    } else {
                        auto      &native                 = *static_cast<VulkanDevice *>(device);
                        auto      &fn                     = const_cast<VulkanInstanceFunctions &>(native.GetVulkanInstance().GetInstanceFn());
                        const auto saved                  = fn.vkGetPhysicalDeviceProperties2;
                        const auto before                 = native.GetTransientPool().GetStats().allocations;
                        fn.vkGetPhysicalDeviceProperties2 = [](VkPhysicalDevice, VkPhysicalDeviceProperties2 *out) {
                            static_cast<VkPhysicalDeviceDepthStencilResolveProperties *>(out->pNext)->supportedDepthResolveModes =
                                VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                        };
                        auto unsupported                  = context->CompileFrame(lease, probe.graph);
                        fn.vkGetPhysicalDeviceProperties2 = saved;
                        ASSERT_TRUE(std::holds_alternative<FrameError>(unsupported));
                        EXPECT_EQ(std::get<FrameError>(unsupported).code, FrameErrorCode::UNSUPPORTED);
                        EXPECT_EQ(native.GetTransientPool().GetStats().allocations, before);
                    }
                }
                auto compiled = context->CompileFrame(lease, probe.graph);
                if (const auto *error = std::get_if<FrameError>(&compiled); error && error->code == FrameErrorCode::UNSUPPORTED) {
                    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
                    continue;
                }
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
                ++supported;
                auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
                if (GetParam() == 2 && samples == SampleCount::X2 && workers == 1 && mode == 0) {
                    auto &fn            = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
                    depthClose          = fn.closeList;
                    depthCloseCalls     = 0;
                    fn.closeList        = FailSecondDepthClose;
                    auto failedDispatch = context->DispatchEncode(plan, pool.get());
                    fn.closeList        = depthClose;
                    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(failedDispatch));
                    auto failed = context->TryCollectEncode(std::get<EncodingTicket>(failedDispatch));
                    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(failed));
                    EXPECT_EQ(std::get<EncodingFailed>(failed).error.cause.nativeCode, static_cast<int64_t>(E_FAIL));
                    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
                    lease    = Begin();
                    compiled = context->CompileFrame(lease, probe.graph);
                    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
                    plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
                }
                auto dispatched = context->DispatchEncode(plan, pool.get());
                ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
                auto       ticket    = std::get<EncodingTicket>(dispatched);
                auto       collected = context->TryCollectEncode(ticket);
                const auto start     = std::chrono::steady_clock::now();
                const auto deadline  = start + 5s;
                while (std::holds_alternative<FramePending>(collected) && std::chrono::steady_clock::now() < deadline) {
                    gputest::PollWait(start);
                    collected = context->TryCollectEncode(ticket);
                }
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
                auto recording = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
                ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
                Complete(1);
                const auto pixels = TakeReadbackBytes(*context);
                ASSERT_EQ(pixels.size(), 256u);
                for (uint32_t i = 0; i < 64; ++i) {
                    EXPECT_EQ(pixels[i * 4], 0);
                    EXPECT_EQ(pixels[i * 4 + 1], 0);
                    passed[mode] += pixels[i * 4 + 2] == 255;
                }
                EXPECT_GT(passed[mode], 0u);
                EXPECT_LT(passed[mode], 64u);
                if (workers == 1)
                    serialPixels[mode] = pixels;
                else
                    EXPECT_EQ(serialPixels[mode], pixels);
            }
            if (passed[0] && passed[1])
                EXPECT_LT(passed[0], passed[1]);
        }
    }
    if (!supported)
        GTEST_SKIP() << "Native MIN/MAX depth resolve is unavailable";
}

TEST_P(IndexedRaster, DepthClippingMatchesWithDepthTestDisabled)
{
    const auto lease          = Begin();
    auto       probe          = MakeGraph(lease, IndexType::U32, 3);
    const auto outside        = Uniform(lease, {0, 0, 2, 0});
    auto       data           = probe.graph->GetData();
    auto      &draw           = std::get<FrameRasterPass>(data.passes[1]).draws.back();
    draw.depth                = {};
    draw.groups[0].bufferUses = {{0, static_cast<uint32_t>(outside.offset)}};
    probe.graph               = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
    auto recording            = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels(false);
}

TEST_P(IndexedRaster, FirstResourceUploadFeedsIndexedDrawBeforeResident)
{
    InitResourceManager();
    const uint64_t               epoch = context->GetDeviceEpoch();
    const std::array<Vector3, 3> positions{Vector3{-1.f, -1.f, 0.f}, Vector3{-1.f, 3.f, 0.f}, Vector3{3.f, -1.f, 0.f}};
    const std::array<Vector4, 3> colors{Vector4{1, 1, 1, 1}, Vector4{1, 1, 1, 1}, Vector4{1, 1, 1, 1}};
    const std::array<uint16_t, 3> indices{0, 1, 2};
    auto built = MeshBuilder().SetPositions(positions).SetColors(colors).SetIndices(indices).Build();
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(built));
    auto meshProxy = resourceHost->CreateMeshWithMetadata(
        std::get<MeshGeometryData>(std::move(built)), Uuid::CreateWithSeed(127), 1u, 1u, epoch);
    ownedMeshes.push_back(meshProxy);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(resourceManager->ApplyResourceOps(resourceHost->DrainPendingOps(), 0)));
    context->WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(resourceManager->BeginFrameBoundary(1, context->PollCompletedSerial())));
    const auto *slot = resourceManager->FindMeshReadOnly(meshProxy.GetHandle());
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
    ASSERT_TRUE(slot->vertexBuffer.IsValid());
    ASSERT_TRUE(slot->indexBuffer.IsValid());

    const auto        lease = Begin();
    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shaders[0])));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shaders[1])));
    const auto vbuf     = Import(builder, slot->vertexBuffer, CopyBufferState::COMMON, true);
    const auto ibuf     = Import(builder, slot->indexBuffer, CopyBufferState::COMMON, true);
    const auto left     = Uniform(lease, {0, 0, .2f, 0});
    const auto right    = Uniform(lease, {0, 0, .6f, 0});
    const auto middle   = Uniform(lease, {0, 0, .4f, 0});
    const auto red      = Uniform(lease, {1, 0, 0, 1});
    const auto green    = Uniform(lease, {0, 1, 0, 1});
    const auto blue     = Uniform(lease, {0, 0, 1, 1});
    const auto scale    = Uniform(lease, {1, 1, 0, 0});
    const auto uniforms = Import(builder, left.buffer, CopyBufferState::HOST_WRITE, true);
    FrameRasterPass pass;
    pass.color       = ImageOf(builder, false);
    pass.depth       = RasterDepthAttachment{ImageOf(builder, true)};
    const auto color = pass.color;
    for (uint32_t i = 0; i < 3; ++i) {
        const bool  alternate = i % 2;
        const auto &view      = i == 0 ? left : i == 1 ? right : middle;
        const auto &tint      = i == 0 ? red : i == 1 ? green : blue;
        RasterDraw  draw;
        draw.shader     = shaders[alternate];
        ASSERT_FALSE(slot->renderMeshData.streams.empty());
        draw.vertices   = {{{vbuf, slot->vertexBufferOffset, slot->vertexBufferSize}, slot->renderMeshData.streams.front().stride}};
        draw.attributes = {{0, 0, 0, Format::F_RG32, "POSITION", 0}, {1, 0, 12, Format::F_RGBA32, "COLOR", 0}};
        draw.indexed    = RasterIndexedDraw{{ibuf, slot->indexBufferOffset, slot->indexBufferSize}, IndexType::U16, {3, 1, 0, 0, 0}};
        RasterBindingDraft bindings;
        bindings.uniforms = {{2, 0, {uniforms, 0, scale.size}, static_cast<uint32_t>(scale.offset)},
                             {0, 0, {uniforms, 0, view.size}, static_cast<uint32_t>(view.offset)},
                             {1, alternate ? 1u : 0u, {uniforms, tint.offset, tint.size}, 0}};
        draw.depth        = {true, true, CompareOp::LESS};
        if (i < 2)
            draw.scissor = {{static_cast<int32_t>(i * 4), 0}, {4, 8}};
        const auto refl = context->GetShaderReflection(draw.shader);
        ASSERT_TRUE(refl != nullptr);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(bindings))));
        pass.draws.push_back(std::move(draw));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    const auto readbackMem = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
    Probe      probe;
    probe.readbackSize     = 8 * 8 * 4;
    probe.readback         = CreateBackendBuffer(*context, probe.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
    const auto      output = Import(builder, probe.readback, CopyBufferState::HOST_READ, false);
    BufferImageCopy region;
    region.imageExtent = {8, 8, 1};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({output, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({output, 0, probe.readbackSize})));
    probe.graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    auto recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels();
}

TEST_P(IndexedRaster, InvalidRangesBindingsAndDepthAreRejected)
{
    const auto lease = Begin();
    auto       probe = MakeGraph(lease, IndexType::U16, 3);
    for (uint32_t fault = 0; fault < 12; ++fault) {
        auto       data     = probe.graph->GetData();
        auto      &pass     = std::get<FrameRasterPass>(data.passes[1]);
        auto      &draw     = pass.draws.front();
        auto       bindings = ResolveRasterBindings(draw);
        const auto uniform  = [&](uint32_t set) -> RasterUniformBinding  &{
            return *std::ranges::find_if(bindings.uniforms, [&](const auto &value) { return value.set == set; });
        };
        switch (fault) {
        case 0: draw.indexed->range.size = 2; break;
        case 1: draw.vertices[0].range.size = UINT64_MAX; break;
        case 2: draw.attributes[0].binding = 9; break;
        case 3: uniform(2).range.buffer.graph++; break;
        case 4: uniform(2).dynamicOffset = UINT32_MAX; break;
        case 5: pass.depth->load = LoadOp::DONT_CARE; break;
        case 6: pass.depth.reset(); break;
        case 7: std::erase_if(bindings.uniforms, [](const auto &value) { return value.set == 1; }); break;
        case 8: uniform(2).binding = 7; break;
        case 9: uniform(2).dynamicOffset = 1; break;
        case 10: uniform(1).dynamicOffset = 256; break;
        case 11: data.passes.erase(data.passes.begin()); break;
        }
        const auto refl = context->GetShaderReflection(draw.shader);
        ASSERT_TRUE(refl != nullptr);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(bindings))));
        auto graph = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->CompileFrame(lease, graph))) << fault;
    }
    auto recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels();
}

TEST_P(IndexedRaster, DescriptorBudgetFailureRollsBackForSameLeaseRetry)
{
    info.resourceDescriptors = 3;
    info.descriptorSets      = 3;
    ResetContext();
    const auto lease = Begin();
    auto       probe = MakeGraph(lease, IndexType::U16, 4);
    for (uint32_t retry = 0; retry < 2; ++retry) {
        auto result = context->CompileFrame(lease, probe.graph);
        ASSERT_TRUE(std::holds_alternative<FrameError>(result));
        EXPECT_EQ(std::get<FrameError>(result).code, FrameErrorCode::OUT_OF_MEMORY);
    }
    auto  data = probe.graph->GetData();
    auto &pass = std::get<FrameRasterPass>(data.passes[1]);
    pass.draws.resize(1);
    probe.graph    = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
    auto recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording)));
    Complete(1);
}

TEST_P(IndexedRaster, SlangResolverBuildsProgramBeforeGraphFreeze)
{
    ShaderCompilerSlang compiler;
    auto               *previous = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    Finally          restore{[&] { ShaderCompilerFactory::Get().Register(previous); }};
    ShaderFileSystem source;
    source.AddVirtualFile("Indexed.slang", std::string(kGpuResourceAttributes) + "#define MATERIAL_BINDING 0\n" + kGpuIndexedSource);
    ShaderResolver      resolver(nullptr, nullptr, source, 1, 1);
    ShaderVariantSchema schema;
    RasterShaderRequest request;
    request.vertex.relativePath = "Indexed.slang";
    request.vertex.entry        = "VSMain";
    request.vertex.stage        = ShaderStageFlagBit::VS;
    request.vertex.target       = static_cast<uint32_t>(GetParam() == 2 ? ShaderTarget::DXIL : ShaderTarget::SPIRV);
    request.vertex.schema       = &schema;
    request.vertex.schemaFp     = HashSchema(schema);
    request.fragment            = request.vertex;
    request.fragment.entry      = "FSMain";
    request.fragment.stage      = ShaderStageFlagBit::FS;
    request.dynamicUniforms     = {{0, 0}, {2, 0}};
    auto resolved               = ResolveRasterShader(*context, resolver, request);
    if (auto *error = std::get_if<FrameError>(&resolved))
        FAIL() << error->message;
    shaders[0]           = std::get<ShaderHandle>(resolved);
    const auto lease     = Begin();
    auto       probe     = MakeGraph(lease, IndexType::U32, 3);
    auto       recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels();
    request.dynamicUniforms.push_back({0, 0});
    EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveRasterShader(*context, resolver, request)));
    request.vertex.stage = ShaderStageFlagBit::FS;
    EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveRasterShader(*context, resolver, request)));
}

TEST_P(IndexedRaster, PipelinesAreSharedAndWorkersDoNotResolveBindings)
{
    PipelineProbe native(*device);
    const auto    lease = Begin();
    auto          probe = MakeGraph(lease);
    afterCompile        = [&] {
        EXPECT_EQ(native.pipelines.load(), 2u);
        if (GetParam() != 2) {
            if (static_cast<VulkanDevice *>(device)->IsDescriptorHeapEnabled()) {
                EXPECT_GT(native.descriptors.load(), 0u);
            } else {
                EXPECT_EQ(native.descriptors.load(), 8u); // Two shader layouts x (set 0 + set 2) + four distinct set 1 groups.
            }
        }
        native.frozen = true;
    };
    auto recording = Record(lease, probe);
    afterCompile   = {};
    ASSERT_TRUE(recording);
    EXPECT_EQ(native.lateWrites.load(), 0u);
    EXPECT_EQ(native.pipelines.load(), 2u);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels();
}

TEST_P(IndexedRaster, SparseShaderSetsKeepTheirActualSetNumbers)
{
    ShaderCompilerSlang compiler;
    auto               *previous = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    Finally          restore{[&] { ShaderCompilerFactory::Get().Register(previous); }};
    ShaderFileSystem source;
    source.AddVirtualFile("Sparse.slang", std::string(kGpuResourceAttributes) + R"(
        struct Params { [AuroraField("tint")] float4 tint; };
        [AuroraResource(2,0,"fixture/sparse")] [[vk::binding(0,2)]] ConstantBuffer<Params> material : register(b0, space2);
        struct Varying { float4 position : SV_Position; float4 color : COLOR; };
        Varying VSMain(float2 position : POSITION, float4 color : COLOR) {
            Varying v; v.position = float4(position, 0, 1); v.color = color; return v;
        }
        float4 FSMain(Varying v) : SV_Target { return v.color * material.tint; }
    )");
    ShaderResolver      resolver(nullptr, nullptr, source, 1, 1);
    ShaderVariantSchema schema;
    RasterShaderRequest request;
    request.vertex.relativePath = "Sparse.slang";
    request.vertex.entry        = "VSMain";
    request.vertex.stage        = ShaderStageFlagBit::VS;
    request.vertex.target       = static_cast<uint32_t>(GetParam() == 2 ? ShaderTarget::DXIL : ShaderTarget::SPIRV);
    request.vertex.schema       = &schema;
    request.vertex.schemaFp     = HashSchema(schema);
    request.fragment            = request.vertex;
    request.fragment.entry      = "FSMain";
    request.fragment.stage      = ShaderStageFlagBit::FS;
    request.dynamicUniforms     = {{2, 0}};
    auto resolved               = ResolveRasterShader(*context, resolver, request);
    if (auto *error = std::get_if<FrameError>(&resolved))
        FAIL() << error->message;
    const auto resolvedShader = std::get<ShaderHandle>(resolved);
    const auto resolvedRefl   = context->GetShaderReflection(resolvedShader);
    ASSERT_TRUE(resolvedRefl != nullptr);
    const auto lease = Begin();
    auto       probe = MakeGraph(lease, IndexType::U16, 2);
    auto       data  = probe.graph->GetData();
    data.shaders.push_back({resolvedShader, resolvedRefl});
    for (auto &draw : std::get<FrameRasterPass>(data.passes[1]).draws) {
        draw.shader         = resolvedShader;
        auto       bindings = ResolveRasterBindings(draw);
        const auto tint     = *std::ranges::find_if(bindings.uniforms, [](const auto &value) { return value.set == 1; });
        bindings.uniforms   = {{2, 0, {tint.range.buffer, 0, tint.range.size}, static_cast<uint32_t>(tint.range.offset)}};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *resolvedRefl, std::move(bindings))));
        draw.depth = {};
    }
    probe.graph    = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
    auto recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels(false);
}

TEST_P(IndexedRaster, PreparedSceneViewsResolveExactFallbackAndDrawOwnedPackets)
{
    const uint64_t epoch          = context->GetDeviceEpoch();
    auto           materialSource = HostMaterialData({device->GetAPI(), epoch});
    const SceneId  scene{0, 1};
    const ViewportId viewport{0, 1};
    const RenderResourceKey mesh{Uuid::CreateWithSeed(751), 1, 1, epoch};
    const RenderResourceKey red{Uuid::CreateWithSeed(752), 1, 1, epoch}, blue{Uuid::CreateWithSeed(753), 1, 1, epoch};

    InitResourceManager();
    const std::array<Vector3, 4>  positions{Vector3{-0.8f, -0.8f, 0}, Vector3{-0.8f, 0.8f, 0}, Vector3{0.8f, -0.8f, 0}, Vector3{0.8f, 0.8f, 0}};
    const std::array<uint32_t, 6> indices{0, 1, 2, 2, 1, 3};
    auto built = MeshBuilder().SetPositions(positions).SetIndices(indices).AddLod(indices, 0.5f).Build();
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(built));
    auto meshProxy = resourceHost->CreateMeshWithMetadata(
        std::get<MeshGeometryData>(std::move(built)), mesh.product, mesh.revision, mesh.usageVariant, mesh.deviceEpoch, {2.f});
    ownedMeshes.push_back(meshProxy);

    auto redMatProxy = resourceHost->CreateMaterialWithData(
        std::make_shared<RenderMaterialData>(materialSource), red.product, red.revision, red.usageVariant, red.deviceEpoch);
    auto redInstProxy = redMatProxy.GetDefaultInstance();
    auto blueMatData  = materialSource;
    blueMatData.techniques.front().parameters.values[0].value = MakeShaderData(Vector4{0.f, 0.f, 1.f, 1.f});
    auto blueInstProxy = resourceHost->CreateMaterialInstanceWithData(
        redMatProxy, std::make_shared<RenderMaterialData>(std::move(blueMatData)), blue.product, blue.revision, blue.usageVariant, blue.deviceEpoch);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(resourceManager->ApplyResourceOps(resourceHost->DrainPendingOps(), 0)));
    context->WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(resourceManager->BeginFrameBoundary(1, context->PollCompletedSerial())));
    const auto *meshSlot = resourceManager->FindMeshReadOnly(meshProxy.GetHandle());
    ASSERT_NE(meshSlot, nullptr);
    ASSERT_EQ(meshSlot->state, ResidencyState::RESIDENT);

    CpuSceneStore store;
    FramePacket   packet;
    packet.sequence = 1;
    packet.commands = {CreateScene{scene, {}}, CreateViewport{viewport, {}}};
    for (uint32_t i = 0; i != 2; ++i) {
        RenderMeshDesc meshDesc;
        meshDesc.mesh           = {mesh, 1};
        meshDesc.material       = {i ? blue : red, 1};
        meshDesc.meshHandle     = meshProxy.GetHandle();
        meshDesc.materialHandle = i ? blueInstProxy.GetHandle() : redInstProxy.GetHandle();
        auto world              = RenderIdentityMatrix();
        world.v[0] = world.v[5] = 2.5f;
        world.v[12]             = i * 8.0f;
        world.v[14]             = 0.5f;
        ViewDesc view;
        view.scene           = scene;
        view.output          = viewport;
        view.view.v[12]      = -static_cast<float>(i) * 8.0f;
        view.projection.v[0] = view.projection.v[5] = .5f;
        view.cameraPosition                         = {i * 8.0f, 0, i * 4.0f};
        packet.commands.emplace_back(CreateRenderEntity{{scene, {i, 1}}, world, {}, meshDesc});
        packet.commands.emplace_back(CreateView{{i, 1}, view});
    }
    ASSERT_TRUE(store.Apply(packet).Succeeded());

    FramePacket update;
    update.sequence = 2;
    for (uint32_t i = 0; i != 2; ++i) {
        auto entityMesh                   = *std::get<CreateRenderEntity>(packet.commands[2 + i * 2]).mesh;
        entityMesh.mesh.resource.revision = 2;
        entityMesh.mesh.bindingRevision   = 2;
        update.commands.emplace_back(SetRenderMesh{{scene, {i, 1}}, entityMesh, 1});
    }
    ASSERT_TRUE(store.Apply(update).Succeeded());
    auto bindings = std::make_shared<std::vector<ResolvedResourceBinding>>();
    auto meshVer  = std::make_shared<ResourceVersionData>();
    meshVer->resource = mesh;
    meshVer->metadata = {AABB{{-.8f, -.8f, 0}, {.8f, .8f, 0}}, {2.f}};
    for (uint32_t i = 0; i != 2; ++i) {
        auto desiredMesh     = mesh;
        desiredMesh.revision = 2;
        bindings->push_back({{{scene, {i, 1}}, ResourceBindingSlot::MESH, 2, 2}, desiredMesh, meshVer});
        auto matVer      = std::make_shared<ResourceVersionData>();
        matVer->resource = i ? blue : red;
        bindings->push_back({{{scene, {i, 1}}, ResourceBindingSlot::MATERIAL, 1, 1}, i ? blue : red, matVer});
    }
    auto frame     = store.Freeze();
    auto program   = std::get<PreparedSceneProgram>(BuildPreparedSceneProgram(*frame, bindings, 1, {}, {}, {}, resourceManager.get()));
    auto scheduler = ScenePrepareScheduler::Create({3});
    auto submitted =
        scheduler.scheduler->Submit(*frame, program.work.systems, std::move(program.work.kernel), program.work.partitions, program.work.outputs);
    ASSERT_TRUE(submitted.Accepted());
    auto prepared = std::get<std::shared_ptr<const PreparedFrame>>(CollectPreparedScene(program, submitted.group->Wait()));
    frame.reset();
    ASSERT_FALSE(store.IsFrozen());

    const auto        lease = Begin();
    FrameGraphBuilder builder;
    FrameBuildInputs  inputs;
    inputs.slot     = lease;
    inputs.prepared = prepared;
    FrameComposer        composer(*context, builder, inputs, nullptr, nullptr, resourceManager.get());
    MaterialBindingCache materialCache;
    materialCache.BeginFrame(composer.GetGraphId(), composer.GetDeviceEpoch());

    // Invalid handles and out-of-range LODs must fail explicitly.
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.ResolveMaterialBinding({}, Name("opaque"), 1u, false)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(composer.ResolveMeshDraw(meshProxy.GetHandle(), 99u, 0u, ShaderHandle{})));

    FrameRasterPass pass;
    pass.color       = ImageOf(builder, false);
    const auto color = pass.color;

    SceneDynamicBatchUploader batchUploader;
    batchUploader.BeginFrame(composer.GetGraphId());
    std::vector<uint32_t> viewObjIndices;
    for (uint32_t i = 0; i != 2; ++i) {
        ASSERT_EQ(prepared->views[i].preparedDraws.size(), 1u);
        const auto &item = prepared->views[i].preparedDraws[0];
        EXPECT_EQ(item.lodIndex, i);
        const auto &obj = prepared->views[i].preparedObjects[item.objectIndex];
        SceneObjectGpuData gpuObj;
        gpuObj.world     = obj.world;
        gpuObj.prevWorld = obj.world;
        gpuObj.entityId  = obj.entity.entity.index;
        viewObjIndices.push_back(batchUploader.AppendObject(gpuObj));
    }
    auto uploadedBatch = batchUploader.Flush(composer);
    ASSERT_TRUE(std::holds_alternative<SceneDynamicBatchUploadResult>(uploadedBatch));
    const auto &batchUpload = std::get<SceneDynamicBatchUploadResult>(uploadedBatch);

    for (uint32_t i = 0; i != 2; ++i) {
        const auto &item  = prepared->views[i].preparedDraws[0];
        const auto  vmask = composer.ResolveMeshVertexMask(item.mesh, false);
        ASSERT_TRUE(vmask.has_value());
        auto matRes = composer.ResolveMaterialBinding(item.material, Name("opaque"), *vmask, false);
        ASSERT_TRUE(std::holds_alternative<ResolvedMaterialBinding>(matRes))
            << (std::holds_alternative<FrameError>(matRes) ? std::get<FrameError>(matRes).message : "");
        const auto &mat = std::get<ResolvedMaterialBinding>(matRes);
        ASSERT_TRUE(mat.shader.IsValid());

        auto meshRes = composer.ResolveMeshDraw(item.mesh, item.lodIndex, item.subMeshIndex, mat.shader);
        ASSERT_TRUE(std::holds_alternative<ResolvedMeshDraw>(meshRes));
        const auto &meshDraw = std::get<ResolvedMeshDraw>(meshRes);
        EXPECT_EQ(meshDraw.indexed.range.offset, meshSlot->indexBufferOffset + meshSlot->renderMeshData.lods[i].offset);

        const MaterialBindingQuery query{
            .shader             = mat.shader,
            .instance           = item.material,
            .instanceVersion    = mat.instanceVersion,
            .templateVersion    = mat.templateVersion,
            .textureVersionHash = mat.textureVersionHash,
            .usesBindless       = mat.usesBindless,
            .paramBuffer        = mat.paramBuffer,
            .paramOffset        = mat.paramOffset,
            .paramSize          = mat.paramSize,
            .uniformBinding     = mat.uniformBinding,
            .textures           = mat.textures,
            .samplers           = mat.samplers,
        };
        auto set2Res = materialCache.Resolve(composer, query);
        ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(set2Res));
        auto set3Res = batchUploader.BuildSet3Group(composer, mat.shader, batchUpload);
        ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(set3Res));

        const auto                    &view = prepared->views[i].view;
        const shared::OpaquePassParams params{view.projection * view.view, {view.cameraPosition.x, view.cameraPosition.y, view.cameraPosition.z, 1}};
        PassResourceBindings           passValues(shared::GetOpaquePassReflection());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(passValues.UniformData(shared::OpaquePassBindings::gOpaquePass, params)));

        RasterDraw draw;
        draw.shader     = mat.shader;
        draw.vertices   = meshDraw.vertices;
        draw.attributes = meshDraw.attributes;
        draw.indexed    = meshDraw.indexed;
        draw.scissor    = {{int32_t(i * 4), 0}, {4, 8}};
        const PassResourceBindings *set1Groups[]{&passValues};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            PassResourceBindings::ApplySets(composer, draw.shader, 1u << 1, set1Groups, draw.groups)));
        draw.groups[2] = std::get<FrameBindingGroupUse>(set2Res);
        draw.groups[3] = std::get<FrameBindingGroupUse>(set3Res);

        const SceneDrawPushConstants push{.objectIndex = viewObjIndices[i], .materialParamOffset = mat.paramOffset, .auxOffset = 0u, .flags = 0u};
        const auto                   refl = composer.GetShaderReflection(draw.shader);
        ASSERT_TRUE(refl != nullptr && !refl->pushConstants.empty());
        draw.pushConstants.stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        draw.pushConstants.size   = static_cast<uint32_t>(sizeof(SceneDrawPushConstants));
        std::memcpy(draw.pushConstants.data.data(), &push, sizeof(SceneDrawPushConstants));
        pass.draws.push_back(std::move(draw));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    const auto readbackMem = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
    Probe      probe;
    probe.readbackSize     = 256;
    probe.readback         = CreateBackendBuffer(*context, probe.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
    const auto      target = Import(builder, probe.readback, CopyBufferState::HOST_READ, false);
    BufferImageCopy region;
    region.imageExtent = {8, 8, 1};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({target, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({target, 0, 256})));
    probe.graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    prepared.reset();
    auto recording = Record(lease, probe);
    ASSERT_TRUE(recording);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);
    Pixels();
}

INSTANTIATE_TEST_SUITE_P(Backends, IndexedRaster, testing::Values(0u, 1u, 2u));

TEST_P(IndexedRaster, SelectedColorAndDepthMipLayersMatchExtentsAndParallelDraws)
{
    for (const auto workers : {1u, 3u}) {
        for (const auto layers : {1u, 2u}) {
            workerCount = workers;
            ResetContext();
            const auto lease = Begin();
            auto       probe = MakeGraph(lease, IndexType::U16, 70, true);
            auto       data  = probe.graph->GetData();
            for (auto &image : data.images) {
                const bool depth             = image.descriptor.format == PixelFormat::D32;
                image.descriptor.extent      = depth ? Extent3D{32, 32, 1} : Extent3D{16, 16, 1};
                image.descriptor.mipLevels   = depth ? 3 : 2;
                image.descriptor.arrayLayers = layers;
                image.image                  = CreateBackendImage(*context, image.descriptor);
                ASSERT_TRUE(image.image.IsValid());
            }
            for (auto &operation : data.passes) {
                if (auto *pass = std::get_if<FrameRasterPass>(&operation)) {
                    pass->colorView   = {1, layers - 1};
                    pass->depth->view = {2, layers - 1};
                } else if (auto *copy = std::get_if<BufferImageCopyPass>(&operation)) {
                    copy->region.subRange.level     = 1;
                    copy->region.subRange.baseLayer = layers - 1;
                }
            }
            for (uint32_t invalid = 0; invalid < 3; ++invalid) {
                auto  bad  = data;
                auto &pass = std::get<FrameRasterPass>(bad.passes[1]);
                if (invalid == 0)
                    pass.depth->view.mip = 1;
                else if (invalid == 1)
                    pass.depth->view.layer = 2;
                else
                    pass.draws[0].scissor.extent.width = 9;
                EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(probe.graph->GetId(), std::move(bad)))));
            }
            probe.graph    = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
            auto recording = Record(lease, probe);
            ASSERT_TRUE(recording);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
            Complete(1);
            Pixels();
        }
    }
}

TEST_P(IndexedRaster, MultisamplePipelineAndResolveFollowLastParallelFragment)
{
    for (const auto workers : {1u, 3u})
        for (const auto layers : {1u, 2u}) {
            workerCount = workers;
            ResetContext();
            const auto lease              = Begin();
            auto       probe              = MakeGraph(lease, IndexType::U16, 70, true);
            auto       data               = probe.graph->GetData();
            auto      &source             = data.images[0];
            source.image                  = {};
            source.transient              = true;
            source.descriptor.samples     = SampleCount::X4;
            source.descriptor.arrayLayers = layers;
            source.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET;
            source.final                  = ImageLayout::GENERAL;
            FrameGraphImage resolved;
            resolved.descriptor.format      = PixelFormat::RGBA8_UNORM;
            resolved.descriptor.extent      = {16, 16, 1};
            resolved.descriptor.mipLevels   = 2;
            resolved.descriptor.arrayLayers = layers;
            resolved.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
            resolved.image                  = CreateBackendImage(*context, resolved.descriptor);
            ASSERT_TRUE(resolved.image.IsValid());
            const GraphImageHandle target{probe.graph->GetId(), static_cast<uint32_t>(data.images.size())};
            data.images.push_back(std::move(resolved));
            for (auto &operation : data.passes) {
                if (auto *pass = std::get_if<FrameRasterPass>(&operation)) {
                    pass->colorView = {0, layers - 1};
                    pass->depth.reset();
                    pass->colorResolve = RasterColorResolve{target, {1, pass->load == LoadOp::LOAD ? layers - 1 : 0}};
                    if (pass->load == LoadOp::LOAD)
                        pass->store = StoreOp::DONT_CARE;
                    for (auto &draw : pass->draws) {
                        draw.depth = {};
                        if (pass->load == LoadOp::LOAD)
                            draw.scissor = {{4, 0}, {4, 8}};
                    }
                } else if (auto *copy = std::get_if<BufferImageCopyPass>(&operation)) {
                    copy->image                     = target;
                    copy->region.subRange.level     = 1;
                    copy->region.subRange.baseLayer = layers - 1;
                }
            }
            if (layers == 2) {
                auto       copy        = std::get<BufferImageCopyPass>(data.passes.back());
                auto      &output      = data.buffers[copy.buffer.index];
                const auto readbackMem = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
                probe.readbackSize     = 512;
                probe.readback         = CreateBackendBuffer(*context, probe.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
                ASSERT_TRUE(probe.readback.IsValid());
                output.buffer                  = probe.readback;
                output.size                    = probe.readbackSize;
                copy.region.subRange.baseLayer = 0;
                copy.region.bufferOffset       = 256;
                data.passes.emplace_back(copy);
                data.exports.push_back({copy.buffer, 256, 256});
            }
            probe.graph    = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
            auto recording = Record(lease, probe);
            ASSERT_TRUE(recording);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
            Complete(1);
            const auto bytes = TakeReadbackBytes(*context);
            ASSERT_EQ(bytes.size(), probe.readbackSize);
            CheckPixels(bytes);
            if (layers == 2) {
                for (uint32_t y = 0; y < 8; ++y)
                    for (uint32_t x = 0; x < 8; ++x) {
                        const auto offset = 256 + (y * 8 + x) * 4;
                        EXPECT_EQ(bytes[offset], x < 4 ? 255 : 0);
                        EXPECT_EQ(bytes[offset + 1], x < 4 ? 0 : 255);
                        EXPECT_EQ(bytes[offset + 2], 0);
                        EXPECT_EQ(bytes[offset + 3], 255);
                    }
            }
        }
}

TEST_P(IndexedRaster, MultisampleDepthLoadAndLayerSelectionMatchSerialAndParallel)
{
    for (const bool resolveEachPass : {false, true})
        for (const auto samples : {SampleCount::X2, SampleCount::X4, SampleCount::X8})
            for (const auto workers : {1u, 3u})
                for (const auto layers : {1u, 2u}) {
                    SCOPED_TRACE(testing::Message() << resolveEachPass << "/" << static_cast<uint32_t>(samples) << "/" << workers << "/" << layers);
                    workerCount = workers;
                    ResetContext();
                    const auto lease = Begin();
                    auto       probe = MakeGraph(lease, IndexType::U16, 70, true);
                    auto       data  = probe.graph->GetData();
                    for (uint32_t i = 0; i < 2; ++i) {
                        auto &image                  = data.images[i];
                        image.image                  = {};
                        image.transient              = true;
                        image.descriptor.samples     = samples;
                        image.descriptor.arrayLayers = layers;
                        image.descriptor.usage       = i ? ImageUsageFlagBit::DEPTH_STENCIL : ImageUsageFlagBit::RENDER_TARGET;
                        image.final                  = ImageLayout::GENERAL;
                    }
                    FrameGraphImage resolved;
                    resolved.descriptor.format      = PixelFormat::RGBA8_UNORM;
                    resolved.descriptor.extent      = {16, 16, 1};
                    resolved.descriptor.mipLevels   = 2;
                    resolved.descriptor.arrayLayers = layers;
                    resolved.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
                    resolved.image                  = CreateBackendImage(*context, resolved.descriptor);
                    ASSERT_TRUE(resolved.image.IsValid());
                    const GraphImageHandle target{probe.graph->GetId(), static_cast<uint32_t>(data.images.size())};
                    data.images.push_back(std::move(resolved));
                    for (auto &operation : data.passes) {
                        if (auto *pass = std::get_if<FrameRasterPass>(&operation)) {
                            pass->colorView = pass->depth->view = {0, layers - 1};
                            pass->colorResolve                  = RasterColorResolve{target, {1, layers - 1}};
                            if (pass->load == LoadOp::LOAD)
                                pass->store = pass->depth->store = StoreOp::DONT_CARE;
                        } else if (auto *copy = std::get_if<BufferImageCopyPass>(&operation)) {
                            copy->image                     = target;
                            copy->region.subRange.level     = 1;
                            copy->region.subRange.baseLayer = layers - 1;
                        }
                    }
                    if (!resolveEachPass) {
                        auto &first  = std::get<FrameRasterPass>(data.passes[1]);
                        auto &last   = std::get<FrameRasterPass>(data.passes[2]);
                        auto  finish = last;
                        finish.draws.clear();
                        first.colorResolve.reset();
                        last.colorResolve.reset();
                        last.store = last.depth->store = StoreOp::STORE;
                        data.passes.insert(data.passes.begin() + 3, std::move(finish));
                    }
                    if (layers == 2) {
                        // Clearing another cell between STORE and LOAD must not overwrite the selected depth.
                        auto poison = std::get<FrameRasterPass>(data.passes[1]);
                        poison.draws.clear();
                        poison.colorResolve.reset();
                        poison.colorView = poison.depth->view = {0, 0};
                        poison.depth->clear                   = 0.f;
                        poison.sideEffect                     = true;
                        data.passes.insert(data.passes.begin() + 2, std::move(poison));
                    }
                    probe.graph = std::make_shared<const FrozenFrameGraph>(probe.graph->GetId(), std::move(data));
                    PipelineProbe pipelines(*device);
                    afterCompile   = [&] { pipelines.frozen = true; };
                    auto recording = Record(lease, probe);
                    afterCompile   = {};
                    ASSERT_TRUE(recording);
                    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
                    Complete(1);
                    Pixels();
                    EXPECT_LE(pipelines.pipelines.load(), 4u);
                    EXPECT_EQ(pipelines.lateWrites.load(), 0u);
                }
}

TEST_P(IndexedRaster, SkeletalStorageUsesIntegerSlotsExactRangesAndTwoInflightPoses)
{
    ShaderCompilerSlang compiler;
    auto               *previous = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    Finally          restore{[&] { ShaderCompilerFactory::Get().Register(previous); }};
    ShaderFileSystem files;
    ASSERT_TRUE(LoadTestShaderSources(files));
    files.AddVirtualFile("SkinReadback.slang", R"(
        #include <aurora/materials/Skinning.slangh>
        struct Varying { float4 position : SV_Position; float3 color : COLOR0; };
        Varying VSMain(float3 p : POSITION, uint4 joints : JOINTS, float4 weights : WEIGHTS) {
            Varying result;
            result.position = float4(SkinPosition(p, joints, weights), 1);
            float3 normal = SkinNormal(float3(1, 0, 0), joints, weights);
            float4 tangent = SkinTangent(float4(0, 1, 0, 1), normal, joints, weights);
            result.color = float3(normal.x * 0.5 + 0.5, tangent.y, 0.25);
            return result;
        }
        float4 FSMain(Varying input) : SV_Target { return float4(input.color, 1); }
    )");
    ShaderResolver      resolver(nullptr, nullptr, files, 1, 1);
    ShaderVariantSchema schema;
    RasterShaderRequest request;
    request.vertex.relativePath = "SkinReadback.slang";
    request.vertex.entry        = "VSMain";
    request.vertex.stage        = ShaderStageFlagBit::VS;
    request.vertex.target       = static_cast<uint32_t>(GetParam() == 2 ? ShaderTarget::DXIL : ShaderTarget::SPIRV);
    request.vertex.schema       = &schema;
    request.vertex.schemaFp     = HashSchema(schema);
    request.fragment            = request.vertex;
    request.fragment.entry      = "FSMain";
    request.fragment.stage      = ShaderStageFlagBit::FS;
    const auto created          = ResolveRasterShader(*context, resolver, request);
    if (const auto *error = std::get_if<FrameError>(&created)) {
        FAIL() << error->message;
    }
    const auto shader = std::get<ShaderHandle>(created);
    const auto refl   = context->GetShaderReflection(shader);
    ASSERT_TRUE(refl != nullptr);
    ASSERT_EQ(refl->resources.size(), 1u);
    EXPECT_EQ(refl->resources[0].elementStride, 16u);
    EXPECT_EQ(refl->resources[0].bufferKind, ShaderBufferKind::STRUCTURED);
    EXPECT_EQ(refl->resources[0].access, ShaderResourceAccess::READ_ONLY);
    struct Vertex {
        Vector3                position;
        Vector3                unusedNormal{0, 0, 1};
        std::array<uint8_t, 4> joints{0, 1, 0, 0};
        Vector4                weights{.25f, .75f, 0, 0};
    };
    const std::array<Vertex, 6> vertices{{{{-1, -1, .5f}}, {{1, -1, .5f}}, {{-1, 1, .5f}}, {{-1, 1, .5f}}, {{1, -1, .5f}}, {{1, 1, .5f}}}};
    const auto                  make = [&](BackendFrameSlot lease, bool flipped) {
        Probe             probe;
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
        FrameBuildInputs inputs;
        inputs.slot = lease;
        FrameComposer composer(*context, builder, inputs);
        const auto    vertexData = composer.Upload(std::as_bytes(std::span{vertices}), BufferUsageFlagBit::VERTEX);
        EXPECT_TRUE(std::holds_alternative<RasterBufferRange>(vertexData));
        if (!std::holds_alternative<RasterBufferRange>(vertexData)) {
            return probe;
        }
        const auto      color = ImageOf(builder, false);
        FrameRasterPass pass;
        pass.color = color;
        for (uint32_t instance = 0; instance < 2; ++instance) {
            std::array<Matrix4, 4> palette;
            for (uint32_t joint = 0; joint < 2; ++joint) {
                auto &matrix           = palette[joint * 2];
                matrix                 = Matrix4::Identity();
                matrix[0].x            = ((instance != 0) != flipped) ? -.5f : .5f;
                matrix[3].x            = (instance ? 1.f : -1.f) * (joint ? .6f : .2f);
                palette[joint * 2 + 1] = matrix.InverseTranspose();
            }
            const auto storage = composer.Upload(std::as_bytes(std::span{palette}), BufferUsageFlagBit::STORAGE);
            EXPECT_TRUE(std::holds_alternative<RasterBufferRange>(storage));
            if (!std::holds_alternative<RasterBufferRange>(storage)) {
                return probe;
            }
            const auto range = std::get<RasterBufferRange>(storage);
            EXPECT_EQ(range.size, sizeof(palette));
            RasterDraw draw;
            draw.shader     = shader;
            draw.command    = {6, 1, 0, 0};
            draw.scissor    = {{0, 0}, {8, 8}};
            draw.vertices   = {{std::get<RasterBufferRange>(vertexData), sizeof(Vertex)}};
            draw.attributes = {{0, 0, offsetof(Vertex, position), Format::F_RGB32, "POSITION", 0},
                               {1, 0, offsetof(Vertex, joints), Format::U_RGBA8, "JOINTS", 0},
                               {2, 0, offsetof(Vertex, weights), Format::F_RGBA32, "WEIGHTS", 0}};
            if (!refl->pushConstants.empty()) {
                const SceneDrawPushConstants push{};
                ShaderStageFlags             stages{};
                for (const auto &pc : refl->pushConstants) {
                    stages |= pc.stageFlags;
                }
                draw.pushConstants.stages = stages.value != 0u ? stages : ShaderStageFlags(ShaderStageFlagBit::VS);
                draw.pushConstants.size   = static_cast<uint32_t>(sizeof(SceneDrawPushConstants));
                std::memcpy(draw.pushConstants.data.data(), &push, sizeof(SceneDrawPushConstants));
            }
            PassResourceBindings bindings(shared::GetSkinningBatchReflection());
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(bindings.Storage(shared::SkinningBatchBindings::gSkinningPalette, range)));
            const PassResourceBindings *groups[]{&bindings};
            const auto                  applied = PassResourceBindings::Apply(composer, draw, groups);
            if (const auto *applyError = std::get_if<FrameError>(&applied)) {
                ADD_FAILURE() << applyError->message;
                return probe;
            }
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(applied));
            pass.draws.push_back(std::move(draw));
        }
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
        const auto readbackMem       = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
        probe.readbackSize           = 8 * 8 * 4;
        probe.readback               = CreateBackendBuffer(*context, probe.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
        const auto      outputBuffer = Import(builder, probe.readback, CopyBufferState::HOST_READ, false);
        BufferImageCopy region;
        region.imageExtent = {8, 8, 1};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({outputBuffer, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({outputBuffer, 0, probe.readbackSize})));
        const auto frozen = builder.Freeze();
        EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
        if (const auto *graph = std::get_if<std::shared_ptr<const FrozenFrameGraph>>(&frozen)) {
            probe.graph = *graph;
        }
        return probe;
    };
    const auto firstLease = Begin();
    const auto first      = make(firstLease, false);
    ASSERT_NE(first.graph, nullptr);
    auto firstRecording = Record(firstLease, first);
    ASSERT_NE(firstRecording, nullptr);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->AllocateFrameUpload(firstLease, sizeof(Matrix4) * 2, 64)));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(firstRecording, first, 1)));
    const auto secondLease = Begin();
    const auto second      = make(secondLease, true);
    ASSERT_NE(second.graph, nullptr);
    auto secondRecording = Record(secondLease, second);
    ASSERT_NE(secondRecording, nullptr);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(secondRecording, second, 2)));
    Complete(2);
    const auto readbacks = context->ConsumeCompletedReadbacks();
    ASSERT_EQ(readbacks.size(), 2u);
    for (uint32_t frame = 0; frame < 2; ++frame) {
        const auto it = std::ranges::find_if(readbacks, [&](const CompletedReadback &r) { return r.requestId == frame + 1; });
        ASSERT_NE(it, readbacks.end());
        ASSERT_TRUE(it->succeeded);
        ASSERT_EQ(it->payload.size(), 256u);
        const auto &pixels = it->payload;
        for (uint32_t y = 0; y < 8; ++y) {
            for (uint32_t x = 0; x < 8; ++x) {
                const auto offset = (y * 8 + x) * 4;
                EXPECT_NEAR(pixels[offset], ((x < 4) != (frame != 0)) ? 255 : 0, 1) << frame << ":" << x << "," << y;
                EXPECT_NEAR(pixels[offset + 1], 255, 1);
                EXPECT_NEAR(pixels[offset + 2], 64, 1);
                EXPECT_EQ(pixels[offset + 3], 255);
            }
        }
    }
}

TEST_P(IndexedRaster, UnifiedYUpOrientationAndCcwCullingMatchAcrossBackends)
{
    EXPECT_FALSE(device->GetCapability().clipSpaceYDown);

    constexpr const char *kYUpSource = R"(
struct VSOut {
    float4 position : SV_Position;
    float4 color    : COLOR0;
};

[shader("vertex")]
VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    if (id < 3) {
        // CCW triangle in +Y up NDC, located strictly in the upper half (y > 0 -> top framebuffer rows).
        const float2 verts[3] = { float2(-0.9, 0.1), float2(0.9, 0.1), float2(0.0, 0.95) };
        o.position = float4(verts[id], 0.0, 1.0);
        o.color    = float4(0.0, 1.0, 0.0, 1.0);
    } else {
        // CW triangle in +Y up NDC, located strictly in the lower half (y < 0); must be back-face culled.
        const float2 verts[3] = { float2(-0.9, -0.95), float2(0.0, -0.1), float2(0.9, -0.95) };
        o.position = float4(verts[id - 3], 0.0, 1.0);
        o.color    = float4(1.0, 0.0, 0.0, 1.0);
    }
    return o;
}

[shader("fragment")]
float4 FSMain(VSOut input) : SV_Target
{
    return input.color;
}
)";
    const auto shader = CompileGpuGraphicsShader(*context, kYUpSource, "VSMain", "FSMain");
    ASSERT_TRUE(shader.IsValid());

    const auto        lease = Begin();
    Probe             probe;
    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    Image::Descriptor colorDesc{};
    colorDesc.format   = PixelFormat::RGBA8_UNORM;
    colorDesc.extent   = {8, 8, 1};
    colorDesc.usage    = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto colorV  = builder.CreateTransient(colorDesc);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(colorV));
    const auto color = std::get<GraphImageHandle>(colorV);

    FrameRasterPass pass;
    pass.color = color;
    pass.load  = LoadOp::CLEAR;
    pass.clear = ClearValue(0.f, 0.f, 0.f, 1.f);
    RasterDraw draw;
    draw.shader   = shader;
    draw.command  = {6, 1, 0, 0};
    draw.cullMode = CullModeFlagBits::BACK;
    draw.scissor  = {{0, 0}, {8, 8}};
    pass.draws.push_back(std::move(draw));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));

    const auto readbackMem = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
    probe.readbackSize     = 8 * 8 * 4;
    probe.readback         = CreateBackendBuffer(*context, probe.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
    ASSERT_TRUE(probe.readback.IsValid());
    const auto      outputBuffer = Import(builder, probe.readback, CopyBufferState::HOST_READ, false);
    BufferImageCopy region{};
    region.imageExtent = {8, 8, 1};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({outputBuffer, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({outputBuffer, 0, probe.readbackSize})));
    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    probe.graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    auto recording = Record(lease, probe);
    ASSERT_NE(recording, nullptr);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(SubmitWithReadback(recording, probe)));
    Complete(1);

    const auto pixels = TakeReadbackBytes(*context);
    ASSERT_EQ(pixels.size(), 256u);
    // Row 2, col 4 is inside the +Y upper-half CCW green triangle.
    const size_t topCenter = (2u * 8u + 4u) * 4u;
    EXPECT_EQ(pixels[topCenter + 0], 0u);
    EXPECT_EQ(pixels[topCenter + 1], 255u);
    EXPECT_EQ(pixels[topCenter + 2], 0u);
    EXPECT_EQ(pixels[topCenter + 3], 255u);
    // Row 6, col 4 is in the -Y lower half where the CW red triangle must have been back-face culled.
    const size_t bottomCenter = (6u * 8u + 4u) * 4u;
    EXPECT_EQ(pixels[bottomCenter + 0], 0u);
    EXPECT_EQ(pixels[bottomCenter + 1], 0u);
    EXPECT_EQ(pixels[bottomCenter + 2], 0u);
    EXPECT_EQ(pixels[bottomCenter + 3], 255u);
}

TEST_P(IndexedRaster, PushConstantsExecuteIdenticallyAcrossRasterAndCompute)
{
    constexpr const char *kRasterPushSource = R"(
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraPushConstantAttribute {};

struct DrawPush {
    float4 color;
    uint4  tag;
};
[AuroraPushConstant]
[[vk::push_constant]] ConstantBuffer<DrawPush> gPush
#if AURORA_TARGET_DXIL
    : register(b7, space0)
#endif
;

[shader("vertex")]
float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    const float2 verts[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    return float4(verts[id], 0.0, 1.0);
}

[shader("fragment")]
float4 FSMain() : SV_Target
{
    return gPush.color;
}
)";

    constexpr const char *kComputePushSource = R"(
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraPushConstantAttribute {};

struct ComputePush {
    uint4 payload;
};
[AuroraPushConstant]
[[vk::push_constant]] ConstantBuffer<ComputePush> gPush
#if AURORA_TARGET_DXIL
    : register(b6, space0)
#endif
;

[AuroraResource(0, 0, "test/compute_push.slang")]
[[vk::binding(0, 0)]] RWStructuredBuffer<uint4> gOut
#if !AURORA_TARGET_MSL
    : register(u0, space0)
#endif
;

[shader("compute")]
[numthreads(1, 1, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    gOut[0] = gPush.payload;
}
)";

    const auto gfxShader = CompileGpuGraphicsShader(*context, kRasterPushSource, "VSMain", "FSMain");
    const auto cmpShader = CompileGpuComputeShader(*context, kComputePushSource, "CSMain");
    ASSERT_TRUE(gfxShader.IsValid() && cmpShader.IsValid());

    struct DrawPushData {
        float    color[4];
        uint32_t tag[4];
    };
    struct ComputePushData {
        uint32_t payload[4];
    };
    static_assert(sizeof(DrawPushData) == 32);
    static_assert(sizeof(ComputePushData) == 16);

    const auto        lease = Begin();
    Probe             probe;
    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, gfxShader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, cmpShader)));

    Image::Descriptor colorDesc{};
    colorDesc.format  = PixelFormat::RGBA8_UNORM;
    colorDesc.extent  = {8, 4, 1};
    colorDesc.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto colorV = builder.CreateTransient(colorDesc);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(colorV));
    const auto color = std::get<GraphImageHandle>(colorV);

    FrameRasterPass rasterPass;
    rasterPass.color = color;
    rasterPass.load  = LoadOp::CLEAR;
    rasterPass.clear = ClearValue(0.f, 0.f, 0.f, 1.f);
    {
        RasterDraw leftDraw;
        leftDraw.shader               = gfxShader;
        leftDraw.command              = {3, 1, 0, 0};
        leftDraw.scissor              = {{0, 0}, {4, 4}};
        const DrawPushData leftPush{{1.f, 0.25f, 0.f, 1.f}, {1u, 0u, 0u, 0u}};
        leftDraw.pushConstants.size   = sizeof(leftPush);
        leftDraw.pushConstants.stages = ShaderStageFlagBit::FS;
        std::memcpy(leftDraw.pushConstants.data.data(), &leftPush, sizeof(leftPush));
        rasterPass.draws.push_back(std::move(leftDraw));

        RasterDraw rightDraw;
        rightDraw.shader               = gfxShader;
        rightDraw.command              = {3, 1, 0, 0};
        rightDraw.scissor              = {{4, 0}, {4, 4}};
        const DrawPushData rightPush{{0.f, 0.5f, 1.f, 1.f}, {2u, 0u, 0u, 0u}};
        rightDraw.pushConstants.size   = sizeof(rightPush);
        rightDraw.pushConstants.stages = ShaderStageFlagBit::FS;
        std::memcpy(rightDraw.pushConstants.data.data(), &rightPush, sizeof(rightPush));
        rasterPass.draws.push_back(std::move(rightDraw));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(rasterPass))));

    Buffer::Descriptor storageDesc{};
    storageDesc.size   = sizeof(ComputePushData);
    storageDesc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC;
    storageDesc.memory = MemoryType::GPU_ONLY;
    const auto outBufV = builder.CreateTransient(storageDesc);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(outBufV));
    const auto outBuf = std::get<GraphBufferHandle>(outBufV);

    FrameBindingGroupData groupData;
    groupData.layoutOwner = cmpShader;
    groupData.set         = 0;
    groupData.buffers.push_back({0, {outBuf, 0, sizeof(ComputePushData)}});
    auto group = std::make_shared<FrameBindingGroup>(std::move(groupData));

    FrameComputePass computePass;
    computePass.shader          = cmpShader;
    computePass.dispatch        = CmdDispatch{1, 1, 1};
    computePass.groups[0].group = std::move(group);
    computePass.groups[0].bufferUses.push_back({0, 0, FrameAccessMode::WRITE});
    const ComputePushData expectedCompute{{0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u}};
    computePass.pushConstants.size   = sizeof(expectedCompute);
    computePass.pushConstants.stages = ShaderStageFlagBit::CS;
    std::memcpy(computePass.pushConstants.data.data(), &expectedCompute, sizeof(expectedCompute));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(computePass))));

    const auto readbackMem = GetParam() == 2 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
    probe.readbackSize     = 8 * 4 * 4;
    probe.readback         = CreateBackendBuffer(*context, probe.readbackSize, BufferUsageFlagBit::TRANSFER_DST, readbackMem);
    ASSERT_TRUE(probe.readback.IsValid());

    const auto cmpReadback = CreateBackendBuffer(*context, sizeof(ComputePushData), BufferUsageFlagBit::TRANSFER_DST, readbackMem);
    ASSERT_TRUE(cmpReadback.IsValid());

    const auto imgOutHandle = Import(builder, probe.readback, CopyBufferState::HOST_READ, false);
    const auto cmpOutHandle = Import(builder, cmpReadback, CopyBufferState::HOST_READ, false);
    BufferImageCopy region{};
    region.imageExtent = {8, 4, 1};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        builder.Copy(BufferImageCopyPass{imgOutHandle, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
    BufferCopyPass copyOut;
    copyOut.source      = outBuf;
    copyOut.destination = cmpOutHandle;
    copyOut.size        = sizeof(ComputePushData);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(std::move(copyOut))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({imgOutHandle, 0, probe.readbackSize})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({cmpOutHandle, 0, sizeof(ComputePushData)})));

    const auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    probe.graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
    auto recording = Record(lease, probe);
    ASSERT_NE(recording, nullptr);
    const std::array<ReadbackRequest, 2> readbacks{
        MakeBufferReadback(probe.readback, probe.readbackSize, 0, 1),
        MakeBufferReadback(cmpReadback, sizeof(ComputePushData), 0, 2),
    };
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recording, {}, readbacks)));
    Complete(1);

    const auto completedReadbacks = context->ConsumeCompletedReadbacks();
    ASSERT_EQ(completedReadbacks.size(), 2u);
    const auto imgIt = std::ranges::find_if(completedReadbacks, [](const CompletedReadback &r) { return r.requestId == 1; });
    const auto cmpIt = std::ranges::find_if(completedReadbacks, [](const CompletedReadback &r) { return r.requestId == 2; });
    ASSERT_NE(imgIt, completedReadbacks.end());
    ASSERT_NE(cmpIt, completedReadbacks.end());
    ASSERT_TRUE(imgIt->succeeded && cmpIt->succeeded);
    ASSERT_EQ(imgIt->payload.size(), probe.readbackSize);
    ASSERT_EQ(cmpIt->payload.size(), sizeof(ComputePushData));

    const auto  &pixels  = imgIt->payload;
    const size_t leftPx  = (2u * 8u + 1u) * 4u;
    const size_t rightPx = (2u * 8u + 6u) * 4u;
    EXPECT_NEAR(pixels[leftPx + 0], 255, 1);
    EXPECT_NEAR(pixels[leftPx + 1], 64, 1);
    EXPECT_NEAR(pixels[leftPx + 2], 0, 1);
    EXPECT_EQ(pixels[leftPx + 3], 255);
    EXPECT_NEAR(pixels[rightPx + 0], 0, 1);
    EXPECT_NEAR(pixels[rightPx + 1], 128, 1);
    EXPECT_NEAR(pixels[rightPx + 2], 255, 1);
    EXPECT_EQ(pixels[rightPx + 3], 255);

    ComputePushData actualCompute{};
    std::memcpy(&actualCompute, cmpIt->payload.data(), sizeof(actualCompute));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(actualCompute.payload[i], expectedCompute.payload[i]) << "lane=" << i;
}
