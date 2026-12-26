// Blind contract tests for simplified Aurora L1 RHI (simplify-aurora-render-stack).

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Buffer.h>
#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Encoder.h>
#include <aurora/rhi/Image.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/SubmissionResult.h>
#include <aurora/rhi/SwapChain.h>
#include <aurora/rhi/VulkanConfig.h>
#include <common/MockRenderBackend.h>
#include <core/async/ThreadPool.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {
    namespace {

        // ---- Compile-time C++20 contract probes ----

        template <typename Variant, typename Target>
        struct VariantContains : std::false_type {};

        template <typename Target, typename... Alternatives>
        struct VariantContains<std::variant<Alternatives...>, Target>
            : std::bool_constant<(std::is_same_v<Target, Alternatives> || ...)> {};

        template <typename T>
        concept HasEpochField = requires(const T &v) { v.epoch; };

        template <typename T>
        concept HasThreeUintAggregateInit = requires { T{0u, 1u, 1u}; };

        template <typename T>
        concept HasGetDeviceEpoch = requires(const T &b) { b.GetDeviceEpoch(); } || requires { &T::GetDeviceEpoch; };

        template <typename T>
        concept HasCreateSharedImage = requires { &T::CreateSharedImage; };

        template <typename T>
        concept HasCreateSharedBuffer = requires { &T::CreateSharedBuffer; };

        template <typename T>
        concept HasSubmitUploadBatch = requires { &T::SubmitUploadBatch; };

        template <typename T>
        concept HasSetUploadCompletionNotify =
            requires(T &b, std::function<void()> cb) { b.SetUploadCompletionNotify(std::move(cb)); } ||
            requires { &T::SetUploadCompletionNotify; };

        template <typename T>
        concept HasBeginFrameSlot = requires(T &b) { b.BeginFrameSlot(); } || requires { &T::BeginFrameSlot; };

        template <typename T>
        concept HasAttach = requires(T &c) { c.Attach(); } || requires { &T::Attach; };

        template <typename T>
        concept HasDetach = requires(T &c) { c.Detach(); } || requires { &T::Detach; };

        template <typename T>
        concept HasIsAttached = requires(const T &c) { c.IsAttached(); } || requires { &T::IsAttached; };

        template <typename T>
        concept HasExecuteFrame = requires { &T::ExecuteFrame; };

        template <typename T>
        concept HasIndeterminateEnumerator = requires { T::INDETERMINATE; };

        template <typename T>
        concept HasSubmitUncertainEnumerator = requires { T::SUBMIT_UNCERTAIN; };

        template <typename T>
        concept HasBindingModeField = requires(const T &c) { c.bindingMode; };

        template <typename T>
        concept HasAllowTimelineSemaphoreField = requires(const T &c) { c.allowTimelineSemaphore; };

        template <typename T>
        concept HasAllowRenderPass2Field = requires(const T &c) { c.allowRenderPass2; };

        template <typename T>
        concept HasSupportsNativeTimelineField = requires(const T &c) { c.supportsNativeTimeline; };

        template <typename T>
        concept HasCreateOwned =
            requires { T::CreateOwned(1u, 1u); } ||
            requires { T::CreateOwned(1u); } ||
            requires { &T::CreateOwned; };

        template <typename T>
        concept HasCustomPassesField = requires(const T &t) { t.customPasses; };

        template <typename T>
        concept HasCreateDirectFrameContext = requires { &T::CreateDirectFrameContext; };

        template <typename T>
        concept HasCreateResourceGroup = requires { &T::CreateResourceGroup; };

        template <typename T>
        concept HasCreateDescriptorHeap = requires { &T::CreateDescriptorHeap; };

        template <typename T>
        concept HasBlitImage = requires { &T::BlitImage; };

        template <typename T>
        concept HasResolveImage = requires { &T::ResolveImage; };

        template <typename T>
        concept HasCreateGraphicsEncoder = requires { &T::CreateGraphicsEncoder; };

        template <typename T>
        concept HasCreateComputeEncoder = requires { &T::CreateComputeEncoder; };

        template <typename T>
        concept HasQueueUploadBuffer = requires { &T::UploadBuffer; };

        template <typename T>
        concept HasQueueUploadImage = requires { &T::UploadImage; };

        template <typename T>
        concept HasSimplifiedRenderBackendApi = requires(
            T                              &backend,
            const T                        &cbackend,
            std::function<void()>           cb,
            uint64_t                        listenerId,
            uint64_t                        size,
            uint64_t                        align,
            uint64_t                        token,
            std::span<const UploadCommand>  cmds,
            QueueClass                      queueClass,
            SyncPoint                       syncPoint,
            RetireSet                       retireSet,
            const RetireSet                &constRetireSet,
            const FrameContextInit         &ctxInit,
            const BackendBufferDesc        &bufDesc,
            BufferHandle                    bufHandle,
            const BackendImageDesc         &imgDesc,
            ImageHandle                     imgHandle,
            const BackendSamplerDesc       &smpDesc,
            SamplerHandle                   smpHandle,
            BindlessHandle                  bindlessHandle,
            TransientAliasingMode           aliasingMode) {
            { cbackend.GetAPI() } -> std::same_as<API>;
            { cbackend.GetAdapterInfo() } -> std::same_as<const AdapterInfo &>;
            { cbackend.GetCapabilities() } -> std::same_as<const BackendCapabilities &>;
            { backend.CreateBuffer(bufDesc) } -> std::same_as<std::variant<FrameError, BufferHandle>>;
            { backend.DestroyBuffer(bufHandle) } -> std::same_as<FrameOperationResult>;
            { backend.CreateImage(imgDesc) } -> std::same_as<std::variant<FrameError, ImageHandle>>;
            { backend.DestroyImage(imgHandle) } -> std::same_as<FrameOperationResult>;
            { backend.CreateSampler(smpDesc) } -> std::same_as<std::variant<FrameError, SamplerHandle>>;
            { backend.DestroySampler(smpHandle) } -> std::same_as<FrameOperationResult>;
            { backend.RegisterBindlessImage(imgHandle, BindlessResourceKind::SAMPLED_IMAGE) }
                -> std::same_as<std::variant<FrameError, BindlessHandle>>;
            { backend.RegisterBindlessBuffer(bufHandle, BindlessResourceKind::STORAGE_BUFFER, uint64_t{0}, uint64_t{0}) }
                -> std::same_as<std::variant<FrameError, BindlessHandle>>;
            { backend.RegisterBindlessSampler(smpHandle) } -> std::same_as<std::variant<FrameError, BindlessHandle>>;
            { backend.UnregisterBindless(bindlessHandle) } -> std::same_as<FrameOperationResult>;
            { backend.CreateFrameContext(ctxInit) } -> std::same_as<std::variant<FrameError, std::unique_ptr<IFrameContext>>>;
            { backend.AcquireUploadStaging(size, align) } -> std::same_as<std::variant<FrameError, UploadStaging>>;
            { backend.ReleaseUploadStaging(token) } -> std::same_as<FrameOperationResult>;
            { backend.SubmitUploads(cmds, queueClass) } -> std::same_as<std::variant<FrameError, SyncPoint>>;
            { cbackend.QueryUpload(syncPoint) } -> std::same_as<UploadStatus>;
            { cbackend.GetUploadTimelineId() } -> std::same_as<TimelineId>;
            { backend.AddUploadCompletionListener(std::move(cb)) } -> std::same_as<uint64_t>;
            { backend.RemoveUploadCompletionListener(listenerId) } -> std::same_as<void>;
            { cbackend.CaptureRetireSet() } -> std::same_as<RetireSet>;
            { cbackend.IsRetired(constRetireSet) } -> std::same_as<bool>;
            { cbackend.IsPointCompleted(syncPoint) } -> std::same_as<bool>;
            { backend.EnqueueRetire(std::move(retireSet), std::function<void()>{}) } -> std::same_as<void>;
            { backend.ReclaimRetired() } -> std::same_as<size_t>;
            { backend.SetTransientAliasingMode(aliasingMode) } -> std::same_as<bool>;
            { cbackend.GetTransientAliasingMode() } -> std::same_as<TransientAliasingMode>;
            { backend.WaitIdle() } -> std::same_as<void>;
        };

        template <typename T>
        concept HasSimplifiedFrameContextApi = requires(
            T                                       &ctx,
            const T                                 &cctx,
            BackendFrameSlot                         slot,
            std::shared_ptr<const FrozenFrameGraph>  graph,
            std::unique_ptr<BackendCompiledFrame>   &compiled,
            const RenderWorkerPool                  *workerPool,
            const EncodingTicket                    &ticket,
            std::unique_ptr<RecordedFrame>          &recorded,
            std::span<const SurfacePresentItem>      presents,
            std::span<const ReadbackRequest>         readbacks,
            std::span<FrameCompletion>               completions,
            BufferHandle                             buf,
            ImageHandle                              img,
            CopyBufferState                          bufState,
            ImageBoundaryState                       imgState,
            std::function<void()>                    cb) {
            { ctx.BeginSlot() } -> std::same_as<BeginBackendSlotResult>;
            { ctx.AllocateFrameUpload(slot, uint64_t{64}, uint64_t{256}) }
                -> std::same_as<std::variant<FrameError, BackendUploadSlice>>;
            { ctx.Compile(slot, graph) } -> std::same_as<FrameCompileResult>;
            { ctx.Dispatch(compiled, workerPool) } -> std::same_as<FrameDispatchResult>;
            { ctx.TryCollect(ticket) } -> std::same_as<FrameCollectResult>;
            { ctx.Cancel(ticket) } -> std::same_as<FrameOperationResult>;
            { ctx.Submit(recorded, presents, readbacks) } -> std::same_as<FrameSubmitResult>;
            { ctx.Discard(slot) } -> std::same_as<FrameOperationResult>;
            { ctx.PollCompleted(completions) } -> std::same_as<size_t>;
            { ctx.ConsumeReadbacks() } -> std::same_as<std::vector<CompletedReadback>>;
            { cctx.GetTimelineId() } -> std::same_as<TimelineId>;
            { cctx.ExpectedValue(slot) } -> std::same_as<uint64_t>;
            { cctx.CompletedValue() } -> std::same_as<uint64_t>;
            { ctx.TrackBuffer(buf, bufState) } -> std::same_as<FrameOperationResult>;
            { ctx.TrackImage(img, imgState) } -> std::same_as<FrameOperationResult>;
            { cctx.GetBufferState(buf) } -> std::same_as<std::variant<FrameError, TrackedBufferStateSnapshot>>;
            { cctx.GetImageState(img) } -> std::same_as<std::variant<FrameError, TrackedImageStateSnapshot>>;
            { ctx.UntrackBuffer(buf) } -> std::same_as<FrameOperationResult>;
            { ctx.UntrackImage(img) } -> std::same_as<FrameOperationResult>;
            { ctx.SetCompletionNotify(std::move(cb)) } -> std::same_as<void>;
            { ctx.SetGpuProfilingEnabled(true) } -> std::same_as<bool>;
            { cctx.IsGpuProfilingEnabled() } -> std::same_as<bool>;
            { ctx.WaitIdle() } -> std::same_as<void>;
        };

        template <typename T>
        concept HasVulkan12ConfigApi = requires(const T &cfg) {
            { cfg.dynamicRendering } -> std::convertible_to<bool>;
            { cfg.allowSynchronization2 } -> std::convertible_to<bool>;
            { cfg.allowDescriptorIndexing } -> std::convertible_to<bool>;
            { cfg.allowDepthStencilResolve } -> std::convertible_to<bool>;
            { cfg.allowDedicatedTransferQueue } -> std::convertible_to<bool>;
        };

        template <typename T>
        concept HasRenderWorkerPoolWrapApi = requires(
            sky::ThreadPool                       &pool,
            uint64_t                               generation,
            std::span<RenderWorkerContext *const>  contexts,
            const T                               &wrapped) {
            { T::Wrap(pool, generation, contexts) } -> std::same_as<std::variant<FrameError, T>>;
            { wrapped.Get() } -> std::same_as<sky::ThreadPool &>;
            { wrapped.GetWorkerCount() } -> std::same_as<uint32_t>;
            { wrapped.GetGeneration() } -> std::same_as<uint64_t>;
        };

        template <typename T>
        concept HasMinimalBlitEncoderApi = requires(
            T                                  &enc,
            Buffer                             *srcBuf,
            Buffer                             *dstBuf,
            Image                              *img,
            const std::vector<BufferImageCopy> &regions) {
            { enc.CopyBuffer(srcBuf, dstBuf, uint64_t{64}, uint64_t{0}, uint64_t{0}) } -> std::same_as<void>;
            { enc.CopyBufferToImage(srcBuf, img, regions) } -> std::same_as<void>;
            { enc.CopyImageToBuffer(img, dstBuf, regions) } -> std::same_as<void>;
        };

        template <typename T>
        concept HasSimplifiedDeviceApi = requires(T &dev, const T &cdev, const RenderBackendInit &init) {
            { dev.CreateRenderBackend(init) } -> std::same_as<std::variant<FrameError, std::unique_ptr<IRenderBackend>>>;
            { cdev.GetAPI() } -> std::same_as<API>;
            { cdev.GetCapability() } -> std::same_as<const DeviceCapability &>;
            { cdev.WaitIdle() } -> std::same_as<void>;
        };

        template <typename T>
        concept HasTelemetryCoreFields = requires(const T &t) {
            t.totalPasses;
            t.livePasses;
            t.culledPasses;
            t.rasterPasses;
            t.computePasses;
            t.copyPasses;
            t.clearPasses;
            t.drawCalls;
            t.computeDispatches;
            t.barriers;
            t.mergedRenderPasses;
            t.mergedSubpasses;
            t.memorylessImages;
            t.elidedStoreOps;
            t.nativeObjectsCreated;
            t.uploadPayloadBytes;
            t.uploadCopyBytes;
            t.ringHighWaterBytes;
            t.bindingGroupCacheHits;
            t.bindingGroupCacheMisses;
        };

        // 1. Generational handles and frame slots carry no epoch field.
        static_assert(!HasEpochField<BufferHandle>);
        static_assert(!HasEpochField<ImageHandle>);
        static_assert(!HasEpochField<SamplerHandle>);
        static_assert(!HasEpochField<ShaderHandle>);
        static_assert(!HasEpochField<SurfaceHandle>);
        static_assert(!HasEpochField<BackendFrameSlot>);
        static_assert(!HasThreeUintAggregateInit<BufferHandle>);
        static_assert(!HasThreeUintAggregateInit<BackendFrameSlot>);
        static_assert(!BufferHandle{}.IsValid());
        static_assert(!BufferHandle{UINT32_MAX, 1u}.IsValid());
        static_assert(!BufferHandle{0u, 0u}.IsValid());
        static_assert(BufferHandle{0u, 1u}.IsValid());
        static_assert(ImageHandle{7u, 2u}.IsValid());
        static_assert(SamplerHandle{3u, 1u}.IsValid());
        static_assert(ShaderHandle{4u, 5u}.IsValid());
        static_assert(SurfaceHandle{0u, 1u}.IsValid());
        static_assert(!BackendFrameSlot{}.IsValid());
        static_assert(!BackendFrameSlot{UINT32_MAX, 1ull}.IsValid());
        static_assert(!BackendFrameSlot{0u, 0ull}.IsValid());
        static_assert(BackendFrameSlot{0u, 1ull}.IsValid());

        // 2. IRenderBackend and MockRenderBackend drop removed APIs and retain simplified contract.
        static_assert(!HasGetDeviceEpoch<IRenderBackend>);
        static_assert(!HasCreateSharedImage<IRenderBackend>);
        static_assert(!HasCreateSharedBuffer<IRenderBackend>);
        static_assert(!HasSubmitUploadBatch<IRenderBackend>);
        static_assert(!HasSetUploadCompletionNotify<IRenderBackend>);
        static_assert(HasSimplifiedRenderBackendApi<IRenderBackend>);
        static_assert(!HasGetDeviceEpoch<MockRenderBackend>);
        static_assert(!HasBeginFrameSlot<MockRenderBackend>);
        static_assert(!HasExecuteFrame<MockRenderBackend>);
        static_assert(HasSimplifiedRenderBackendApi<MockRenderBackend>);

        // 3. IFrameContext drops Attach/Detach/IsAttached/ExecuteFrame and retains stream contract.
        static_assert(!HasAttach<IFrameContext>);
        static_assert(!HasDetach<IFrameContext>);
        static_assert(!HasIsAttached<IFrameContext>);
        static_assert(!HasExecuteFrame<IFrameContext>);
        static_assert(HasSimplifiedFrameContextApi<IFrameContext>);

        // 4. Two-way FrameSubmitResult and two-state QueueSubmitStatus without INDETERMINATE.
        static_assert(std::variant_size_v<FrameSubmitResult> == 2u);
        static_assert(std::is_same_v<FrameSubmitResult, std::variant<SubmissionRejected, SubmissionAccepted>>);
        static_assert(!HasIndeterminateEnumerator<QueueSubmitStatus>);
        static_assert(!HasSubmitUncertainEnumerator<FrameErrorCode>);
        static_assert(QueueSubmitStatus::ACCEPTED != QueueSubmitStatus::REJECTED);

        // 5. Vulkan 1.2 floor config and unified capabilities.
        static_assert(HasVulkan12ConfigApi<VulkanConfig>);
        static_assert(!HasBindingModeField<VulkanConfig>);
        static_assert(!HasAllowTimelineSemaphoreField<VulkanConfig>);
        static_assert(!HasAllowRenderPass2Field<VulkanConfig>);
        static_assert(!HasSupportsNativeTimelineField<BackendCapabilities>);

        // 6. RenderWorkerPool exposes Wrap only and RenderWorkerContext extends ThreadContext.
        static_assert(HasRenderWorkerPoolWrapApi<RenderWorkerPool>);
        static_assert(!HasCreateOwned<RenderWorkerPool>);
        static_assert(std::is_base_of_v<sky::ThreadContext, RenderWorkerContext>);

        // 7. FrozenFrameGraph drops FrameCustomPass and FrameGraphTelemetry drops customPasses.
        static_assert(std::variant_size_v<FrameGraphPass> == 5u);
        static_assert(VariantContains<FrameGraphPass, BufferCopyPass>::value);
        static_assert(VariantContains<FrameGraphPass, BufferImageCopyPass>::value);
        static_assert(VariantContains<FrameGraphPass, FrameRasterPass>::value);
        static_assert(VariantContains<FrameGraphPass, FrameComputePass>::value);
        static_assert(VariantContains<FrameGraphPass, ClearImagePass>::value);
        static_assert(!HasCustomPassesField<FrameGraphTelemetry>);
        static_assert(HasTelemetryCoreFields<FrameGraphTelemetry>);

        // 8. Legacy direct-mode RHI APIs are removed while minimal BlitEncoder copies remain.
        static_assert(HasSimplifiedDeviceApi<Device>);
        static_assert(!HasCreateDirectFrameContext<Device>);
        static_assert(!HasCreateResourceGroup<Device>);
        static_assert(!HasCreateDescriptorHeap<Device>);
        static_assert(HasMinimalBlitEncoderApi<BlitEncoder>);
        static_assert(!HasBlitImage<BlitEncoder>);
        static_assert(!HasResolveImage<BlitEncoder>);
        static_assert(!HasCreateGraphicsEncoder<CommandBuffer>);
        static_assert(!HasCreateComputeEncoder<CommandBuffer>);
        static_assert(!HasQueueUploadBuffer<Queue>);
        static_assert(!HasQueueUploadImage<Queue>);

        // ---- Runtime test helpers ----

        BackendBufferDesc MakeBufferDesc(uint64_t size, BufferUsageFlags usage, MemoryType memory) noexcept
        {
            BackendBufferDesc desc{};
            desc.size   = size;
            desc.usage  = usage;
            desc.memory = memory;
            return desc;
        }

        BackendImageDesc MakeImageDesc(PixelFormat     format,
                                       uint32_t        width,
                                       uint32_t        height,
                                       ImageUsageFlags usage,
                                       SampleCount     samples = SampleCount::X1) noexcept
        {
            BackendImageDesc desc{};
            desc.imageType   = ImageType::IMAGE_2D;
            desc.format      = format;
            desc.extent      = Extent3D{width, height, 1u};
            desc.mipLevels   = 1u;
            desc.arrayLayers = 1u;
            desc.samples     = samples;
            desc.usage       = usage;
            desc.memory      = MemoryType::GPU_ONLY;
            return desc;
        }

        Image::Descriptor ToRhiImageDesc(const BackendImageDesc &desc) noexcept
        {
            Image::Descriptor rhi{};
            rhi.imageType   = desc.imageType;
            rhi.format      = desc.format;
            rhi.extent      = desc.extent;
            rhi.mipLevels   = desc.mipLevels;
            rhi.arrayLayers = desc.arrayLayers;
            rhi.samples     = desc.samples;
            rhi.usage       = desc.usage;
            rhi.viewUsage   = desc.viewUsage;
            rhi.memory      = desc.memory;
            return rhi;
        }

        std::vector<uint8_t> MakePatternBytes(size_t count, uint8_t seed)
        {
            std::vector<uint8_t> data(count);
            for (size_t i = 0; i < count; ++i) {
                data[i] = static_cast<uint8_t>((static_cast<size_t>(seed) + i * 31u) & 0xFFu);
            }
            return data;
        }

        std::span<const std::byte> AsConstByteSpan(const std::vector<uint8_t> &bytes) noexcept
        {
            return std::span<const std::byte>(reinterpret_cast<const std::byte *>(bytes.data()), bytes.size());
        }

        std::shared_ptr<const FrozenFrameGraph> MakeBufferCopyGraph(uint64_t        graphId,
                                                                    BufferHandle    src,
                                                                    BufferHandle    dst,
                                                                    uint64_t        size,
                                                                    CopyBufferState dstInitial = CopyBufferState::COMMON,
                                                                    CopyBufferState dstFinal   = CopyBufferState::COMMON)
        {
            FrameGraphData   data{};
            FrameGraphBuffer srcBuf{};
            srcBuf.buffer      = src;
            srcBuf.usage       = BufferUsageFlagBit::TRANSFER_SRC;
            srcBuf.size        = size;
            srcBuf.initial     = CopyBufferState::COMMON;
            srcBuf.final       = CopyBufferState::COMMON;
            srcBuf.initialized = true;
            data.buffers.push_back(srcBuf);

            FrameGraphBuffer dstBuf{};
            dstBuf.buffer      = dst;
            dstBuf.usage       = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
            dstBuf.size        = size;
            dstBuf.initial     = dstInitial;
            dstBuf.final       = dstFinal;
            dstBuf.initialized = false;
            data.buffers.push_back(dstBuf);

            BufferCopyPass pass{};
            pass.source            = GraphBufferHandle{graphId, 0u};
            pass.destination       = GraphBufferHandle{graphId, 1u};
            pass.sourceOffset      = 0u;
            pass.destinationOffset = 0u;
            pass.size              = size;
            pass.sideEffect        = true;
            pass.profileLabel      = "BlindCopy";
            data.passes.emplace_back(std::move(pass));
            data.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, 1u}, 0u, size});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        std::shared_ptr<const FrozenFrameGraph>
        MakeMultiBufferCopyGraph(uint64_t graphId, const std::vector<std::pair<BufferHandle, BufferHandle>> &pairs, uint64_t size)
        {
            FrameGraphData data{};
            data.buffers.reserve(pairs.size() * 2u);
            data.passes.reserve(pairs.size());
            data.exports.reserve(pairs.size());

            for (size_t i = 0; i < pairs.size(); ++i) {
                const uint32_t srcIndex = static_cast<uint32_t>(i * 2u);
                const uint32_t dstIndex = srcIndex + 1u;

                FrameGraphBuffer srcBuf{};
                srcBuf.buffer      = pairs[i].first;
                srcBuf.usage       = BufferUsageFlagBit::TRANSFER_SRC;
                srcBuf.size        = size;
                srcBuf.initial     = CopyBufferState::COMMON;
                srcBuf.final       = CopyBufferState::COMMON;
                srcBuf.initialized = true;
                data.buffers.push_back(srcBuf);

                FrameGraphBuffer dstBuf{};
                dstBuf.buffer      = pairs[i].second;
                dstBuf.usage       = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
                dstBuf.size        = size;
                dstBuf.initial     = CopyBufferState::COMMON;
                dstBuf.final       = CopyBufferState::COMMON;
                dstBuf.initialized = false;
                data.buffers.push_back(dstBuf);

                BufferCopyPass pass{};
                pass.source            = GraphBufferHandle{graphId, srcIndex};
                pass.destination       = GraphBufferHandle{graphId, dstIndex};
                pass.sourceOffset      = 0u;
                pass.destinationOffset = 0u;
                pass.size              = size;
                pass.sideEffect        = true;
                pass.profileLabel      = "ParallelCopy";
                data.passes.emplace_back(std::move(pass));
                data.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, dstIndex}, 0u, size});
            }
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        std::shared_ptr<const FrozenFrameGraph> MakeEmptyGraph(uint64_t graphId)
        {
            return std::make_shared<const FrozenFrameGraph>(graphId, FrameGraphData{});
        }

        std::shared_ptr<const FrozenFrameGraph> MakeSurfacePresentGraph(uint64_t                    graphId,
                                                                        SurfaceHandle               surface,
                                                                        const AcquiredSurfaceImage &acquired)
        {
            FrameGraphData  data{};
            FrameGraphImage img{};
            img.image                = acquired.image;
            img.surface              = surface;
            img.surfaceAcquireSerial = acquired.acquireSerial;
            img.descriptor           = acquired.descriptor;
            img.initial              = ImageLayout::UNDEFINED;
            img.final                = ImageLayout::PRESENT;
            img.initialized          = false;
            data.images.push_back(img);

            FrameRasterPass pass{};
            pass.color        = GraphImageHandle{graphId, 0u};
            pass.load         = LoadOp::CLEAR;
            pass.store        = StoreOp::STORE;
            pass.clear        = ClearValue{0.1f, 0.2f, 0.3f, 1.0f};
            pass.sideEffect   = true;
            pass.profileLabel = "SurfaceClear";
            data.passes.emplace_back(std::move(pass));
            data.imageExports.push_back(GraphImageHandle{graphId, 0u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        std::shared_ptr<const FrozenFrameGraph> MakeDepthResolveGraph(uint64_t                graphId,
                                                                      ImageHandle             msaaDepth,
                                                                      const BackendImageDesc &msaaDesc,
                                                                      ImageHandle             resolvedDepth,
                                                                      const BackendImageDesc &resolvedDesc)
        {
            FrameGraphData  data{};
            FrameGraphImage msaaImg{};
            msaaImg.image       = msaaDepth;
            msaaImg.descriptor  = ToRhiImageDesc(msaaDesc);
            msaaImg.initial     = ImageLayout::UNDEFINED;
            msaaImg.final       = ImageLayout::DEPTH_STENCIL_ATTACHMENT;
            msaaImg.initialized = false;
            data.images.push_back(msaaImg);

            FrameGraphImage resolvedImg{};
            resolvedImg.image       = resolvedDepth;
            resolvedImg.descriptor  = ToRhiImageDesc(resolvedDesc);
            resolvedImg.initial     = ImageLayout::UNDEFINED;
            resolvedImg.final       = ImageLayout::TRANSFER_SRC;
            resolvedImg.initialized = false;
            data.images.push_back(resolvedImg);

            RasterDepthAttachment depth{};
            depth.image    = GraphImageHandle{graphId, 0u};
            depth.load     = LoadOp::CLEAR;
            depth.store    = StoreOp::DONT_CARE;
            depth.clear    = 1.0f;
            depth.readOnly = false;
            depth.resolve  = RasterDepthResolve{GraphImageHandle{graphId, 1u}, RasterAttachmentView{0u, 0u}, DepthResolveMode::MINIMUM};

            FrameRasterPass pass{};
            pass.depth        = depth;
            pass.sideEffect   = true;
            pass.profileLabel = "DepthResolve";
            data.passes.emplace_back(std::move(pass));
            data.imageExports.push_back(GraphImageHandle{graphId, 1u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        FrameCollectResult CollectUntilDone(IFrameContext &ctx, const EncodingTicket &ticket)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            for (;;) {
                auto result = ctx.TryCollect(ticket);
                if (!std::holds_alternative<FramePending>(result)) {
                    return result;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return result;
                }
                std::this_thread::yield();
            }
        }

        std::variant<FrameError, std::unique_ptr<RecordedFrame>>
        CompileAndEncode(IFrameContext                                 &ctx,
                         BackendFrameSlot                               slot,
                         const std::shared_ptr<const FrozenFrameGraph> &graph,
                         const RenderWorkerPool                        *workerPool = nullptr)
        {
            auto compileRes = ctx.Compile(slot, graph);
            if (const auto *err = std::get_if<FrameError>(&compileRes)) {
                return *err;
            }
            if (std::holds_alternative<FrameNoWork>(compileRes)) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Unexpected FrameNoWork"};
            }
            auto compiled    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compileRes));
            auto dispatchRes = ctx.Dispatch(compiled, workerPool);
            if (const auto *err = std::get_if<FrameError>(&dispatchRes)) {
                return *err;
            }
            const auto ticket     = std::get<EncodingTicket>(dispatchRes);
            auto       collectRes = CollectUntilDone(ctx, ticket);
            if (auto *recorded = std::get_if<std::unique_ptr<RecordedFrame>>(&collectRes)) {
                return std::move(*recorded);
            }
            if (const auto *err = std::get_if<FrameError>(&collectRes)) {
                return *err;
            }
            if (const auto *failed = std::get_if<EncodingFailed>(&collectRes)) {
                return failed->error;
            }
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Encoding did not produce RecordedFrame"};
        }

        const CompletedReadback *FindReadbackById(const std::vector<CompletedReadback> &items, uint64_t requestId) noexcept
        {
            for (const auto &item : items) {
                if (item.requestId == requestId) {
                    return &item;
                }
            }
            return nullptr;
        }

        void ExpectZeroLiveResources(const MockRenderBackend &backend)
        {
            const auto handles = backend.GetLiveHandleCounts();
            EXPECT_EQ(handles.buffers, 0u);
            EXPECT_EQ(handles.images, 0u);
            EXPECT_EQ(handles.samplers, 0u);
            EXPECT_EQ(handles.shaders, 0u);
            EXPECT_EQ(handles.surfaces, 0u);
            EXPECT_EQ(handles.bindless, 0u);

            const auto resources = backend.GetLiveResourceCounts();
            EXPECT_EQ(resources.buffers, 0u);
            EXPECT_EQ(resources.images, 0u);
            EXPECT_EQ(resources.samplers, 0u);
            EXPECT_EQ(resources.shaders, 0u);
            EXPECT_EQ(resources.surfaces, 0u);
            EXPECT_EQ(resources.bindless, 0u);
        }

        std::variant<FrameError, RenderWorkerPool>
        RebuildWrappedWorkerPool(std::optional<sky::ThreadPool>     &poolStorage,
                                 std::vector<RenderWorkerContext *> &rawContexts,
                                 uint32_t                            workerCount,
                                 uint64_t                            generation)
        {
            // ThreadPool owns and deletes factory-created ThreadContext instances on destruction.
            poolStorage.reset();
            rawContexts.assign(workerCount, nullptr);
            poolStorage.emplace(workerCount, [&rawContexts](uint32_t idx) -> sky::ThreadContext * {
                auto *ctx        = new RenderWorkerContext();
                rawContexts[idx] = ctx;
                return ctx;
            });
            return RenderWorkerPool::Wrap(*poolStorage, generation, rawContexts);
        }

        // ---- 1. Compile-Time Contract Verification ----

        TEST(SimplifyRhiCompileContractTest, HandlesSlotsAndHashOperateWithoutEpoch)
        {
            const BufferHandle h1{0u, 1u};
            const BufferHandle h2{0u, 2u};
            const BufferHandle h3{1u, 1u};
            EXPECT_TRUE(h1.IsValid());
            EXPECT_NE(h1, h2);
            EXPECT_NE(h1, h3);
            EXPECT_LT(h1, h2);

            const BackendHandleHash<BufferHandleTag> hasher{};
            EXPECT_NE(hasher(h1), hasher(h2));
            EXPECT_NE(hasher(h1), hasher(h3));

            const BackendFrameSlot s1{0u, 1ull};
            const BackendFrameSlot s2{0u, 2ull};
            EXPECT_TRUE(s1.IsValid());
            EXPECT_NE(s1, s2);
        }

        TEST(SimplifyRhiCompileContractTest, TwoWaySubmitResultAndVulkan12ConfigDefaults)
        {
            const FrameSubmitResult accepted = SubmissionAccepted{SubmissionToken{BackendFrameSlot{0u, 1ull}, 1ull}};
            const FrameSubmitResult rejected = SubmissionRejected{FrameError{FrameErrorCode::DEVICE_LOST, "lost"}};
            EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(accepted));
            EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(rejected));

            const VulkanConfig cfg{};
            EXPECT_TRUE(cfg.dynamicRendering);
            EXPECT_TRUE(cfg.allowSynchronization2);
            EXPECT_TRUE(cfg.allowDescriptorIndexing);
            EXPECT_TRUE(cfg.allowDepthStencilResolve);
            EXPECT_TRUE(cfg.allowDedicatedTransferQueue);

            EXPECT_TRUE(IsValidUploadQueuePolicy(UploadQueuePolicy::AUTO));
            EXPECT_TRUE(IsValidUploadQueuePolicy(UploadQueuePolicy::PREFER_COPY));
            EXPECT_TRUE(IsValidUploadQueuePolicy(UploadQueuePolicy::FORCE_GRAPHICS));
            EXPECT_FALSE(IsValidUploadQueuePolicy(UploadQueuePolicy::END));
            EXPECT_TRUE(IsValidUploadStatus(UploadStatus::PENDING));
            EXPECT_TRUE(IsValidUploadStatus(UploadStatus::COMPLETE));
            EXPECT_TRUE(IsValidUploadStatus(UploadStatus::FAILED));
            EXPECT_FALSE(IsValidUploadStatus(UploadStatus::END));
        }

        // ---- 2. Ready-to-Use IFrameContext, Monotonic Timeline & Discard ----

        TEST(SimplifyRhiFrameContextTest, ReadyToUseBeginSlotMonotonicValuesAndFrameBusy)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = false;
            MockRenderBackend backend(config);

            FrameContextInit ctxInit{};
            ctxInit.inflightFrames = 2u;
            auto ctxRes            = backend.CreateFrameContext(ctxInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
            ASSERT_NE(ctx, nullptr);

            EXPECT_NE(ctx->GetTimelineId(), INVALID_TIMELINE_ID);
            EXPECT_NE(ctx->GetTimelineId(), backend.GetUploadTimelineId());
            EXPECT_EQ(ctx->CompletedValue(), 0ull);
            EXPECT_EQ(ctx->ExpectedValue(BackendFrameSlot{}), 0ull);

            // Immediately usable without any Attach() call.
            const auto slot1Res = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot1Res));
            const auto slot1 = std::get<BackendFrameSlot>(slot1Res);
            EXPECT_TRUE(slot1.IsValid());
            const uint64_t val1 = ctx->ExpectedValue(slot1);
            EXPECT_EQ(val1, 1ull);

            const auto slot2Res = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2Res));
            const auto slot2 = std::get<BackendFrameSlot>(slot2Res);
            EXPECT_TRUE(slot2.IsValid());
            const uint64_t val2 = ctx->ExpectedValue(slot2);
            EXPECT_GT(val2, val1);

            // All inflight slots occupied -> FrameBusy.
            const auto slot3Res = ctx->BeginSlot();
            EXPECT_TRUE(std::holds_alternative<FrameBusy>(slot3Res));

            const auto srcRes = backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU));
            const auto dstRes = backend.CreateBuffer(
                MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(srcRes));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(dstRes));
            const auto srcBuf = std::get<BufferHandle>(srcRes);
            const auto dstBuf = std::get<BufferHandle>(dstRes);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            const auto graph = MakeBufferCopyGraph(1u, srcBuf, dstBuf, 256u);
            auto       rec1  = CompileAndEncode(*ctx, slot1, graph);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(rec1));
            auto recorded1 = std::move(std::get<std::unique_ptr<RecordedFrame>>(rec1));

            const auto submit1 = ctx->Submit(recorded1);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(submit1));
            EXPECT_EQ(std::get<SubmissionAccepted>(submit1).token.slot, slot1);

            // Discarding slot2 while slot1 is still in flight must not jump ahead of slot1.
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot2)));
            EXPECT_EQ(ctx->CompletedValue(), 0ull);

            // Completing slot1 advances CompletedValue past discarded slot2 and reports slot1 once.
            backend.CompleteTimeline(ctx->GetTimelineId(), val1);
            std::array<FrameCompletion, 4> completions{};
            const size_t                   firstCount = ctx->PollCompleted(completions);
            ASSERT_EQ(firstCount, 1u);
            EXPECT_EQ(completions[0].token.slot, slot1);
            EXPECT_EQ(completions[0].status, FrameCompletionStatus::COMPLETE);
            EXPECT_EQ(ctx->PollCompleted(completions), 0u);
            EXPECT_GE(ctx->CompletedValue(), val2);

            const auto slotAfterRes = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotAfterRes));
            const auto slotAfter = std::get<BackendFrameSlot>(slotAfterRes);
            EXPECT_GT(ctx->ExpectedValue(slotAfter), val2);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slotAfter)));

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFrameContextTest, DiscardAdvancesIdleContextAndUnblocksRetireSet)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = false;
            MockRenderBackend backend(config);

            FrameContextInit ctxInit{};
            ctxInit.inflightFrames = 2u;
            auto ctxRes            = backend.CreateFrameContext(ctxInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

            uint32_t reclaimed = 0u;
            for (uint32_t i = 0; i < 8u; ++i) {
                const auto slotRes = ctx->BeginSlot();
                ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
                const auto     slot = std::get<BackendFrameSlot>(slotRes);
                const uint64_t val  = ctx->ExpectedValue(slot);
                ASSERT_GT(val, 0ull);

                RetireSet retireSet{};
                retireSet.points.push_back(SyncPoint{ctx->GetTimelineId(), val});
                backend.EnqueueRetire(retireSet, [&reclaimed]() { ++reclaimed; });
                EXPECT_FALSE(backend.IsRetired(retireSet));
                EXPECT_EQ(backend.ReclaimRetired(), 0u);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
                EXPECT_GE(ctx->CompletedValue(), val);
                EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val}));
                EXPECT_TRUE(backend.IsRetired(retireSet));
                EXPECT_EQ(backend.ReclaimRetired(), 1u);
            }
            EXPECT_EQ(reclaimed, 8u);
        }

        TEST(SimplifyRhiFrameContextTest, OutOfOrderSubmitIsRejectedToEnforceAscendingBeginSlotOrder)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            FrameContextInit ctxInit{};
            ctxInit.inflightFrames = 3u;
            auto ctxRes            = backend.CreateFrameContext(ctxInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

            const auto srcRes = backend.CreateBuffer(MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU));
            const auto dstRes = backend.CreateBuffer(
                MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(srcRes));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(dstRes));
            const auto srcBuf = std::get<BufferHandle>(srcRes);
            const auto dstBuf = std::get<BufferHandle>(dstRes);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            const auto slot1Res = ctx->BeginSlot();
            const auto slot2Res = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot1Res));
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2Res));
            const auto slot1 = std::get<BackendFrameSlot>(slot1Res);
            const auto slot2 = std::get<BackendFrameSlot>(slot2Res);

            const auto graph1 = MakeBufferCopyGraph(10u, srcBuf, dstBuf, 128u);
            const auto graph2 = MakeBufferCopyGraph(11u, srcBuf, dstBuf, 128u);
            auto       rec1   = CompileAndEncode(*ctx, slot1, graph1);
            auto       rec2   = CompileAndEncode(*ctx, slot2, graph2);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(rec1));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(rec2));
            auto recorded1 = std::move(std::get<std::unique_ptr<RecordedFrame>>(rec1));
            auto recorded2 = std::move(std::get<std::unique_ptr<RecordedFrame>>(rec2));

            // Submitting slot2 before slot1 violates ascending BeginSlot order.
            const auto outOfOrder = ctx->Submit(recorded2);
            EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(outOfOrder));

            const auto inOrder1 = ctx->Submit(recorded1);
            EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(inOrder1));
            if (recorded2 != nullptr) {
                const auto inOrder2 = ctx->Submit(recorded2);
                EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(inOrder2));
            } else {
                (void)ctx->Discard(slot2);
            }

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFrameContextTest, DestructorCleansUpWithoutDetachFreesQuotaAndTerminatesTimeline)
        {
            MockRenderBackendConfig config{};
            config.maxFrameContexts     = 2u;
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto ctx1Res = backend.CreateFrameContext();
            auto ctx2Res = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx1Res));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx2Res));
            EXPECT_EQ(backend.GetActiveFrameContextCount(), 2u);

            // Exceeding maxFrameContexts returns OUT_OF_MEMORY.
            const auto ctx3Fail = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<FrameError>(ctx3Fail));
            EXPECT_EQ(std::get<FrameError>(ctx3Fail).code, FrameErrorCode::OUT_OF_MEMORY);

            auto       ctx1 = std::move(std::get<std::unique_ptr<IFrameContext>>(ctx1Res));
            const auto s1   = ctx1->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(s1));
            const RetireSet retireSet = backend.CaptureRetireSet();
            EXPECT_FALSE(backend.IsRetired(retireSet));

            // Destroying ctx1 without Detach releases quota and terminates its timeline.
            bool retiredCallbackRan = false;
            backend.EnqueueRetire(retireSet, [&retiredCallbackRan]() { retiredCallbackRan = true; });
            ctx1.reset();

            EXPECT_EQ(backend.GetActiveFrameContextCount(), 1u);
            EXPECT_TRUE(backend.IsRetired(retireSet));
            EXPECT_EQ(backend.ReclaimRetired(), 1u);
            EXPECT_TRUE(retiredCallbackRan);

            auto ctx3Res = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx3Res));
            EXPECT_EQ(backend.GetActiveFrameContextCount(), 2u);

            ctx3Res = FrameError{};
            ctx2Res = FrameError{};
            EXPECT_EQ(backend.GetActiveFrameContextCount(), 0u);
        }

        TEST(SimplifyRhiFrameContextTest, SlotUploadCompileAndTrackingBoundaries)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = false;
            MockRenderBackend backend(config);

            FrameContextInit ctxInit{};
            ctxInit.inflightFrames  = 2u;
            ctxInit.uploadRingBytes = 4096u;
            ctxInit.maxUploadBytes  = 4096u;
            auto ctx1Res            = backend.CreateFrameContext(ctxInit);
            auto ctx2Res            = backend.CreateFrameContext(ctxInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx1Res));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx2Res));
            auto ctx1 = std::move(std::get<std::unique_ptr<IFrameContext>>(ctx1Res));
            auto ctx2 = std::move(std::get<std::unique_ptr<IFrameContext>>(ctx2Res));

            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->Discard(BackendFrameSlot{})));
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->AllocateFrameUpload(BackendFrameSlot{}, 64u, 256u)));

            const auto slotRes = ctx1->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            const auto slot = std::get<BackendFrameSlot>(slotRes);

            // Zero-size and ring-exceeding single uploads fail closed.
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->AllocateFrameUpload(slot, 0u, 256u)));
            const auto hugeUpload = ctx1->AllocateFrameUpload(slot, ctxInit.maxUploadBytes + 256u, 256u);
            ASSERT_TRUE(std::holds_alternative<FrameError>(hugeUpload));
            EXPECT_EQ(std::get<FrameError>(hugeUpload).code, FrameErrorCode::OUT_OF_MEMORY);

            const auto okUpload = ctx1->AllocateFrameUpload(slot, 512u, 256u);
            ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(okUpload));
            const auto &slice = std::get<BackendUploadSlice>(okUpload);
            EXPECT_TRUE(slice.buffer.IsValid());
            EXPECT_NE(slice.cpuPtr, nullptr);
            EXPECT_EQ(slice.size, 512u);

            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->Compile(slot, nullptr)));
            EXPECT_TRUE(std::holds_alternative<FrameNoWork>(ctx1->Compile(slot, MakeEmptyGraph(99u))));

            EXPECT_FALSE(ctx1->IsGpuProfilingEnabled());
            EXPECT_TRUE(ctx1->SetGpuProfilingEnabled(true));
            EXPECT_TRUE(ctx1->IsGpuProfilingEnabled());
            EXPECT_TRUE(ctx1->SetGpuProfilingEnabled(false));
            EXPECT_FALSE(ctx1->IsGpuProfilingEnabled());

            // Stream-owned persistent state tracking is strictly isolated per context.
            const auto bufRes = backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY));
            const auto imgRes = backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 16u, 16u, ImageUsageFlagBit::TRANSFER_DST));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes));
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes));
            const auto buf = std::get<BufferHandle>(bufRes);
            const auto img = std::get<ImageHandle>(imgRes);

            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->TrackBuffer(BufferHandle{}, CopyBufferState::COMMON)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->TrackImage(ImageHandle{}, ImageBoundaryState{ImageLayout::UNDEFINED})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx1->TrackBuffer(buf, CopyBufferState::SHADER_READ)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx1->TrackImage(img, ImageBoundaryState{ImageLayout::TRANSFER_DST})));

            const auto bState = ctx1->GetBufferState(buf);
            ASSERT_TRUE(std::holds_alternative<TrackedBufferStateSnapshot>(bState));
            EXPECT_EQ(std::get<TrackedBufferStateSnapshot>(bState).accepted, CopyBufferState::SHADER_READ);
            const auto iState = ctx1->GetImageState(img);
            ASSERT_TRUE(std::holds_alternative<TrackedImageStateSnapshot>(iState));
            EXPECT_EQ(std::get<TrackedImageStateSnapshot>(iState).accepted.At(0u), ImageLayout::TRANSFER_DST);

            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx2->GetBufferState(buf)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx2->GetImageState(img)));

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx1->UntrackBuffer(buf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx1->UntrackImage(img)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->UntrackBuffer(buf)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->UntrackImage(img)));

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx1->Discard(slot)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(ctx1->Discard(slot)));

            ctx1.reset();
            ctx2.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(buf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFrameContextTest, CompletionNotifyFiresAndClearsCleanly)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = false;
            MockRenderBackend backend(config);

            auto ctxRes = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

            std::atomic<uint32_t> notifyCount{0u};
            ctx->SetCompletionNotify([&notifyCount]() { notifyCount.fetch_add(1u, std::memory_order_relaxed); });

            const auto srcBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec1  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot1, MakeBufferCopyGraph(1u, srcBuf, dstBuf, 64u)));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec1)));
            backend.CompleteTimeline(ctx->GetTimelineId(), ctx->ExpectedValue(slot1));
            EXPECT_GE(notifyCount.load(std::memory_order_acquire), 1u);

            const uint32_t countAfterClear = notifyCount.load(std::memory_order_acquire);
            ctx->SetCompletionNotify(nullptr);

            const auto slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec2  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot2, MakeBufferCopyGraph(2u, srcBuf, dstBuf, 64u)));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec2)));
            backend.CompleteTimeline(ctx->GetTimelineId(), ctx->ExpectedValue(slot2));
            EXPECT_EQ(notifyCount.load(std::memory_order_acquire), countAfterClear);

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFrameContextTest, ReadbacksValidateUsageOverflow12ByteFormatAndTrackedFallback)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            config.autoCompleteUploads  = true;
            MockRenderBackend backend(config);

            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));

            const auto srcBuf   = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            const auto dstBuf   = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
            const auto noSrcBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY)));

            // 64x2 RGB32_SFLOAT (12 bytes/pixel) -> row pitch 768 == lcm(256, 12).
            const auto rgb32Img = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(
                PixelFormat::RGB32_SFLOAT, 64u, 2u, ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED)));

            const auto pattern = MakePatternBytes(256u, 0x3Au);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(srcBuf, 0u, AsConstByteSpan(pattern))));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.WriteHostBuffer(dstBuf, 0u, AsConstByteSpan(pattern))));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.WriteHostBuffer(srcBuf, 128u, AsConstByteSpan(pattern))));

            const uint64_t imgBytes   = 64u * 2u * 12u;
            const auto     imgPattern = MakePatternBytes(imgBytes, 0x71u);
            const auto     stagingRes = backend.AcquireUploadStaging(imgBytes, 256u);
            ASSERT_TRUE(std::holds_alternative<UploadStaging>(stagingRes));
            const auto staging = std::get<UploadStaging>(stagingRes);
            std::memcpy(staging.cpuPtr, imgPattern.data(), imgBytes);

            UploadCommand imgUpload{};
            imgUpload.kind          = UploadCommandKind::IMAGE;
            imgUpload.stagingToken  = staging.token;
            imgUpload.stagingOffset = 0u;
            imgUpload.byteSize      = imgBytes;
            imgUpload.dstImage      = rgb32Img;
            imgUpload.imageExtent   = Extent3D{64u, 2u, 1u};
            imgUpload.rowPitch      = 64u * 12u;
            const auto upRes        = backend.SubmitUploads(std::span<const UploadCommand>(&imgUpload, 1u), QueueClass::GRAPHICS);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(upRes));
            EXPECT_EQ(backend.QueryUpload(std::get<SyncPoint>(upRes)), UploadStatus::COMPLETE);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(rgb32Img, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY})));

            // Valid buffer readback + unreferenced context-tracked 12-byte image readback.
            const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec1  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot1, MakeBufferCopyGraph(1u, srcBuf, dstBuf, 256u)));

            ReadbackRequest bufRb{};
            bufRb.requestId = 101u;
            bufRb.kind      = ReadbackKind::BUFFER;
            bufRb.buffer    = dstBuf;
            bufRb.offset    = 0u;
            bufRb.size      = 256u;

            ReadbackRequest imgRb{};
            imgRb.requestId = 102u;
            imgRb.kind      = ReadbackKind::IMAGE;
            imgRb.image     = rgb32Img;
            imgRb.subRange  = ImageSubRange{0u, 1u, 0u, 1u};
            imgRb.extent    = Extent3D{64u, 2u, 1u};

            const std::array<ReadbackRequest, 2> readbacks = {bufRb, imgRb};
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec1, {}, readbacks)));

            std::array<FrameCompletion, 4> completions{};
            EXPECT_EQ(ctx->PollCompleted(completions), 1u);
            const auto completedRbs = ctx->ConsumeReadbacks();
            ASSERT_EQ(completedRbs.size(), 2u);
            const auto *rb101 = FindReadbackById(completedRbs, 101u);
            const auto *rb102 = FindReadbackById(completedRbs, 102u);
            ASSERT_NE(rb101, nullptr);
            ASSERT_NE(rb102, nullptr);
            EXPECT_TRUE(rb101->succeeded);
            EXPECT_EQ(rb101->payload, pattern);
            EXPECT_TRUE(rb102->succeeded);
            EXPECT_EQ(rb102->payload, imgPattern);
            EXPECT_TRUE(ctx->ConsumeReadbacks().empty());

            // Readback on buffer lacking TRANSFER_SRC must be rejected.
            const auto      slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto            rec2  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot2, MakeBufferCopyGraph(2u, srcBuf, dstBuf, 256u)));
            ReadbackRequest badUsageRb{};
            badUsageRb.requestId = 103u;
            badUsageRb.kind      = ReadbackKind::BUFFER;
            badUsageRb.buffer    = noSrcBuf;
            badUsageRb.offset    = 0u;
            badUsageRb.size      = 64u;
            EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(ctx->Submit(rec2, {}, std::span<const ReadbackRequest>(&badUsageRb, 1u))));
            (void)ctx->Discard(slot2);

            // Overflowing readback extent must be rejected without integer wrap.
            const auto      slot3 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto            rec3  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot3, MakeBufferCopyGraph(3u, srcBuf, dstBuf, 256u)));
            ReadbackRequest overflowRb{};
            overflowRb.requestId = 104u;
            overflowRb.kind      = ReadbackKind::IMAGE;
            overflowRb.image     = rgb32Img;
            overflowRb.subRange  = ImageSubRange{0u, 1u, 0u, 1u};
            overflowRb.extent    = Extent3D{UINT32_MAX, UINT32_MAX, 1u};
            EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(ctx->Submit(rec3, {}, std::span<const ReadbackRequest>(&overflowRb, 1u))));
            (void)ctx->Discard(slot3);

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(noSrcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(rgb32Img)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFrameContextTest, AliasingModeAndForceDisableDepthResolveContract)
        {
            // Enabled depth resolve compiles cleanly.
            {
                MockRenderBackendConfig cfg{};
                cfg.forceDisableDepthStencilResolve = false;
                MockRenderBackend backend(cfg);
                EXPECT_TRUE(backend.GetCapabilities().supportsDepthStencilResolve);

                EXPECT_EQ(backend.GetTransientAliasingMode(), TransientAliasingMode::HEAP);
                EXPECT_TRUE(backend.SetTransientAliasingMode(TransientAliasingMode::OBJECT));
                EXPECT_EQ(backend.GetTransientAliasingMode(), TransientAliasingMode::OBJECT);
                EXPECT_FALSE(backend.SetTransientAliasingMode(TransientAliasingMode::END));
                EXPECT_EQ(backend.GetTransientAliasingMode(), TransientAliasingMode::OBJECT);
                EXPECT_TRUE(backend.SetTransientAliasingMode(TransientAliasingMode::HEAP));

                auto       ctx      = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
                const auto msaaDesc = MakeImageDesc(PixelFormat::D32, 16u, 16u, ImageUsageFlagBit::DEPTH_STENCIL, SampleCount::X4);
                const auto resDesc  = MakeImageDesc(
                    PixelFormat::D32, 16u, 16u, ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC, SampleCount::X1);
                const auto msaaImg = std::get<ImageHandle>(backend.CreateImage(msaaDesc));
                const auto resImg  = std::get<ImageHandle>(backend.CreateImage(resDesc));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(msaaImg, ImageBoundaryState{ImageLayout::UNDEFINED})));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(resImg, ImageBoundaryState{ImageLayout::UNDEFINED})));

                const auto slot  = std::get<BackendFrameSlot>(ctx->BeginSlot());
                const auto graph = MakeDepthResolveGraph(1u, msaaImg, msaaDesc, resImg, resDesc);
                {
                    const auto comp = ctx->Compile(slot, graph);
                    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp));
                }
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));

                ctx.reset();
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(msaaImg)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(resImg)));
                backend.WaitIdle();
                backend.ReclaimRetired();
                ExpectZeroLiveResources(backend);
            }

            // Force-disabled depth resolve rejects depth MSAA resolve with UNSUPPORTED.
            {
                MockRenderBackendConfig cfg{};
                cfg.forceDisableDepthStencilResolve = true;
                cfg.forceDisableResidencySet        = true;
                MockRenderBackend backend(cfg);
                EXPECT_FALSE(backend.GetCapabilities().supportsDepthStencilResolve);
                EXPECT_FALSE(backend.GetCapabilities().supportsResidencySet);

                auto       ctx      = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
                const auto msaaDesc = MakeImageDesc(PixelFormat::D32, 16u, 16u, ImageUsageFlagBit::DEPTH_STENCIL, SampleCount::X4);
                const auto resDesc  = MakeImageDesc(
                    PixelFormat::D32, 16u, 16u, ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC, SampleCount::X1);
                const auto msaaImg = std::get<ImageHandle>(backend.CreateImage(msaaDesc));
                const auto resImg  = std::get<ImageHandle>(backend.CreateImage(resDesc));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(msaaImg, ImageBoundaryState{ImageLayout::UNDEFINED})));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(resImg, ImageBoundaryState{ImageLayout::UNDEFINED})));

                const auto slot  = std::get<BackendFrameSlot>(ctx->BeginSlot());
                const auto graph = MakeDepthResolveGraph(2u, msaaImg, msaaDesc, resImg, resDesc);
                const auto comp  = ctx->Compile(slot, graph);
                ASSERT_TRUE(std::holds_alternative<FrameError>(comp));
                EXPECT_EQ(std::get<FrameError>(comp).code, FrameErrorCode::UNSUPPORTED);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));

                ctx.reset();
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(msaaImg)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(resImg)));
                backend.WaitIdle();
                backend.ReclaimRetired();
                ExpectZeroLiveResources(backend);
            }
        }

        // ---- 3. Independent Timelines, RetireSet & Upload Ring ----

        TEST(SimplifyRhiTimelineAndUploadTest, UploadCompletionDoesNotAdvanceGraphicsTimelineOrRetireEncodingSlots)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = false;
            config.autoCompleteUploads  = true;
            MockRenderBackend backend(config);

            FrameContextInit ctxInit{};
            ctxInit.inflightFrames = 3u;
            auto ctx               = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext(ctxInit)));

            const auto srcBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            // Slot 1 is submitted and in flight; Slot 2 is actively encoding.
            const auto     slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            const uint64_t val1  = ctx->ExpectedValue(slot1);
            auto           rec1  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot1, MakeBufferCopyGraph(1u, srcBuf, dstBuf, 128u)));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec1)));

            const auto     slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            const uint64_t val2  = ctx->ExpectedValue(slot2);

            const RetireSet retireSet = backend.CaptureRetireSet();
            bool            released  = false;
            backend.EnqueueRetire(retireSet, [&released]() { released = true; });

            // Async upload completes immediately on uploadTimeline.
            const auto staging = std::get<UploadStaging>(backend.AcquireUploadStaging(64u, 256u));
            std::memset(staging.cpuPtr, 0xAB, 64u);
            UploadCommand cmd{};
            cmd.kind         = UploadCommandKind::BUFFER;
            cmd.stagingToken = staging.token;
            cmd.byteSize     = 64u;
            cmd.dstBuffer    = dstBuf;
            const auto upRes = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), QueueClass::TRANSFER);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(upRes));
            EXPECT_EQ(backend.QueryUpload(std::get<SyncPoint>(upRes)), UploadStatus::COMPLETE);

            // Graphics timeline and in-flight/encoding RetireSet must remain incomplete.
            EXPECT_EQ(ctx->CompletedValue(), 0ull);
            EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val1}));
            EXPECT_FALSE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val2}));
            EXPECT_FALSE(backend.IsRetired(retireSet));
            EXPECT_EQ(backend.ReclaimRetired(), 0u);
            EXPECT_FALSE(released);

            backend.CompleteTimeline(ctx->GetTimelineId(), val1);
            EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctx->GetTimelineId(), val1}));
            EXPECT_FALSE(backend.IsRetired(retireSet));
            EXPECT_EQ(backend.ReclaimRetired(), 0u);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot2)));
            EXPECT_GE(ctx->CompletedValue(), val2);
            EXPECT_TRUE(backend.IsRetired(retireSet));
            EXPECT_EQ(backend.ReclaimRetired(), 1u);
            EXPECT_TRUE(released);

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiTimelineAndUploadTest, ReclaimRetiredExecutesReleasersOutsideLocksAndResourceLastUseMerges)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = false;
            MockRenderBackend backend(config);

            auto ctxA = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
            auto ctxB = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));

            const auto     slotA = std::get<BackendFrameSlot>(ctxA->BeginSlot());
            const auto     slotB = std::get<BackendFrameSlot>(ctxB->BeginSlot());
            const uint64_t valA  = ctxA->ExpectedValue(slotA);
            const uint64_t valB  = ctxB->ExpectedValue(slotB);

            ResourceLastUse lastUse{};
            lastUse.Record(INVALID_TIMELINE_ID, 10u);
            lastUse.Record(ctxA->GetTimelineId(), 0u);
            EXPECT_TRUE(lastUse.Empty());

            lastUse.Record(ctxA->GetTimelineId(), valA + 5u);
            lastUse.Record(ctxA->GetTimelineId(), valA);
            ASSERT_EQ(lastUse.points.size(), 1u);
            EXPECT_EQ(lastUse.points[0].value, valA + 5u);

            lastUse.Clear();
            lastUse.Record(ctxA->GetTimelineId(), valA);
            lastUse.Record(ctxB->GetTimelineId(), valB);
            EXPECT_EQ(lastUse.points.size(), 2u);

            const RetireSet multiRetire = lastUse.ToRetireSet();
            bool            outerRan    = false;
            bool            nestedRan   = false;

            // Re-entering IRenderBackend inside the releaser verifies strictly out-of-lock execution.
            backend.EnqueueRetire(multiRetire, [&backend, &outerRan, &nestedRan]() {
                outerRan                = true;
                const auto nestedRetire = backend.CaptureRetireSet();
                const auto tempBuf      = backend.CreateBuffer(MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY));
                if (const auto *h = std::get_if<BufferHandle>(&tempBuf)) {
                    (void)backend.DestroyBuffer(*h);
                }
                backend.EnqueueRetire(nestedRetire, [&nestedRan]() { nestedRan = true; });
            });

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctxA->Discard(slotA)));
            EXPECT_FALSE(backend.IsRetired(multiRetire));
            EXPECT_EQ(backend.ReclaimRetired(), 0u);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctxB->Discard(slotB)));
            EXPECT_TRUE(backend.IsRetired(multiRetire));
            EXPECT_GE(backend.ReclaimRetired(), 1u);
            EXPECT_TRUE(outerRan);
            EXPECT_GE(backend.ReclaimRetired(), 1u);
            EXPECT_TRUE(nestedRan);

            ctxA.reset();
            ctxB.reset();
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiTimelineAndUploadTest, MultiListenerUploadCompletionDoesNotClobberListeners)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteUploads = true;
            MockRenderBackend backend(config);

            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(512u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));

            std::atomic<uint32_t> fired1{0u};
            std::atomic<uint32_t> fired2{0u};
            std::atomic<uint32_t> fired3{0u};
            const uint64_t        id1 = backend.AddUploadCompletionListener([&]() { fired1.fetch_add(1u, std::memory_order_relaxed); });
            const uint64_t        id2 = backend.AddUploadCompletionListener([&]() { fired2.fetch_add(1u, std::memory_order_relaxed); });
            const uint64_t        id3 = backend.AddUploadCompletionListener([&]() { fired3.fetch_add(1u, std::memory_order_relaxed); });
            EXPECT_NE(id1, 0ull);
            EXPECT_NE(id2, 0ull);
            EXPECT_NE(id3, 0ull);
            EXPECT_NE(id1, id2);
            EXPECT_NE(id2, id3);
            EXPECT_NE(id1, id3);

            const auto doUpload = [&](const std::vector<uint8_t> &bytes, uint64_t dstOffset) {
                const auto stg = std::get<UploadStaging>(backend.AcquireUploadStaging(bytes.size(), 256u));
                std::memcpy(stg.cpuPtr, bytes.data(), bytes.size());
                UploadCommand cmd{};
                cmd.kind         = UploadCommandKind::BUFFER;
                cmd.stagingToken = stg.token;
                cmd.byteSize     = bytes.size();
                cmd.dstBuffer    = dstBuf;
                cmd.dstOffset    = dstOffset;
                const auto res   = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), QueueClass::TRANSFER);
                ASSERT_TRUE(std::holds_alternative<SyncPoint>(res));
                EXPECT_EQ(backend.QueryUpload(std::get<SyncPoint>(res)), UploadStatus::COMPLETE);
            };

            const auto payload1 = MakePatternBytes(256u, 0x11u);
            doUpload(payload1, 0u);
            EXPECT_EQ(fired1.load(), 1u);
            EXPECT_EQ(fired2.load(), 1u);
            EXPECT_EQ(fired3.load(), 1u);

            backend.RemoveUploadCompletionListener(id2);
            backend.RemoveUploadCompletionListener(id2);
            backend.RemoveUploadCompletionListener(0ull);
            backend.RemoveUploadCompletionListener(999999ull);

            const auto payload2 = MakePatternBytes(256u, 0x55u);
            doUpload(payload2, 256u);
            EXPECT_EQ(fired1.load(), 2u);
            EXPECT_EQ(fired2.load(), 1u);
            EXPECT_EQ(fired3.load(), 2u);

            // Verify 1.0 copy amplification and exact destination bytes.
            EXPECT_EQ(backend.GetTotalUploadPayloadBytes(), 512ull);
            EXPECT_EQ(backend.GetTotalUploadCopyBytes(), 512ull);
            const auto readBack = backend.ReadMockBuffer(dstBuf);
            ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readBack));
            const auto &actual = std::get<std::vector<uint8_t>>(readBack);
            ASSERT_EQ(actual.size(), 512u);
            EXPECT_TRUE(std::equal(payload1.begin(), payload1.end(), actual.begin()));
            EXPECT_TRUE(std::equal(payload2.begin(), payload2.end(), actual.begin() + 256));

            backend.RemoveUploadCompletionListener(id1);
            backend.RemoveUploadCompletionListener(id3);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiTimelineAndUploadTest, UploadStagingOverflowAndPreSubmitErrorBoundaries)
        {
            MockRenderBackendConfig config{};
            config.deviceUploadRingBytes = 4096u;
            config.autoCompleteUploads   = true;
            MockRenderBackend backend(config);

            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(8192u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY)));

            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.AcquireUploadStaging(0u, 256u)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.AcquireUploadStaging(64u, 0u)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.AcquireUploadStaging(64u, 3u)));

            const auto stg = std::get<UploadStaging>(backend.AcquireUploadStaging(512u, 256u));
            ASSERT_TRUE(stg.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.ReleaseUploadStaging(stg.token)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReleaseUploadStaging(stg.token)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.ReleaseUploadStaging(0ull)));

            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads({}, QueueClass::TRANSFER)));
            UploadCommand badCmd{};
            badCmd.kind         = UploadCommandKind::BUFFER;
            badCmd.stagingToken = 123456ull;
            badCmd.byteSize     = 64u;
            badCmd.dstBuffer    = dstBuf;
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(std::span<const UploadCommand>(&badCmd, 1u), QueueClass::TRANSFER)));

            // Oversized transfer exceeding deviceUploadRingBytes succeeds via overflow staging.
            const auto bigPayload = MakePatternBytes(8192u, 0x2Cu);
            const auto bigStg     = std::get<UploadStaging>(backend.AcquireUploadStaging(8192u, 256u));
            ASSERT_TRUE(bigStg.IsValid());
            std::memcpy(bigStg.cpuPtr, bigPayload.data(), bigPayload.size());
            UploadCommand bigCmd{};
            bigCmd.kind         = UploadCommandKind::BUFFER;
            bigCmd.stagingToken = bigStg.token;
            bigCmd.byteSize     = bigPayload.size();
            bigCmd.dstBuffer    = dstBuf;
            const auto bigRes   = backend.SubmitUploads(std::span<const UploadCommand>(&bigCmd, 1u), QueueClass::TRANSFER);
            ASSERT_TRUE(std::holds_alternative<SyncPoint>(bigRes));
            EXPECT_EQ(backend.QueryUpload(std::get<SyncPoint>(bigRes)), UploadStatus::COMPLETE);

            const auto readBack = backend.ReadMockBuffer(dstBuf);
            ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(readBack));
            EXPECT_EQ(std::get<std::vector<uint8_t>>(readBack), bigPayload);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiTimelineAndUploadTest, UploadQueuePoliciesAndExecutionFailureAdvanceTimeline)
        {
            // FORCE_GRAPHICS and UMA route directly to graphics with zero QFOT/cross-queue sync.
            for (const bool testUma : {false, true}) {
                MockRenderBackendConfig cfg{};
                cfg.uploadQueuePolicy  = testUma ? UploadQueuePolicy::AUTO : UploadQueuePolicy::FORCE_GRAPHICS;
                cfg.capabilities.isUMA = testUma;
                cfg.autoCompleteUploads = true;
                MockRenderBackend backend(cfg);

                const auto buf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY)));
                const auto stg = std::get<UploadStaging>(backend.AcquireUploadStaging(256u, 256u));
                std::memset(stg.cpuPtr, 0x42, 256u);
                UploadCommand cmd{};
                cmd.kind         = UploadCommandKind::BUFFER;
                cmd.stagingToken = stg.token;
                cmd.byteSize     = 256u;
                cmd.dstBuffer    = buf;
                const auto res   = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), QueueClass::TRANSFER);
                ASSERT_TRUE(std::holds_alternative<SyncPoint>(res));

                const auto records = backend.GetUploadRecords();
                ASSERT_EQ(records.size(), 1u);
                EXPECT_FALSE(records[0].usedCopyQueue);
                EXPECT_FALSE(records[0].usedQfot);
                EXPECT_FALSE(records[0].usedCrossQueueSync);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(buf)));
                backend.WaitIdle();
                backend.ReclaimRetired();
                ExpectZeroLiveResources(backend);
            }

            // AUTO switches CopyQueue <-> GraphicsQueue and advances timeline on GPU upload failure.
            {
                MockRenderBackendConfig cfg{};
                cfg.uploadQueuePolicy                  = UploadQueuePolicy::AUTO;
                cfg.autoCompleteUploads                = false;
                cfg.capabilities.isUMA                 = false;
                cfg.capabilities.supportsTransferQueue = true;
                MockRenderBackend backend(cfg);

                std::atomic<uint32_t> listenerCalls{0u};
                const uint64_t        listenerId =
                    backend.AddUploadCompletionListener([&]() { listenerCalls.fetch_add(1u, std::memory_order_relaxed); });

                const auto buf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY)));
                const auto img = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 64u, 4u, ImageUsageFlagBit::TRANSFER_DST)));

                // Pre-submit failure does not stall subsequent uploads.
                backend.InjectNextUploadFailure(FrameError{FrameErrorCode::INVALID_STATE, "injected pre-submit failure"});
                const auto    stgPre = std::get<UploadStaging>(backend.AcquireUploadStaging(128u, 256u));
                UploadCommand preCmd{};
                preCmd.kind         = UploadCommandKind::BUFFER;
                preCmd.stagingToken = stgPre.token;
                preCmd.byteSize     = 128u;
                preCmd.dstBuffer    = buf;
                EXPECT_TRUE(std::holds_alternative<FrameError>(backend.SubmitUploads(std::span<const UploadCommand>(&preCmd, 1u), QueueClass::TRANSFER)));
                (void)backend.ReleaseUploadStaging(stgPre.token);

                // CopyQueue upload followed by execution failure transitions to FAILED and notifies listeners.
                const auto    stg1 = std::get<UploadStaging>(backend.AcquireUploadStaging(128u, 256u));
                UploadCommand cmd1{};
                cmd1.kind         = UploadCommandKind::BUFFER;
                cmd1.stagingToken = stg1.token;
                cmd1.byteSize     = 128u;
                cmd1.dstBuffer    = buf;
                const auto sp1    = std::get<SyncPoint>(backend.SubmitUploads(std::span<const UploadCommand>(&cmd1, 1u), QueueClass::TRANSFER));
                EXPECT_EQ(backend.QueryUpload(sp1), UploadStatus::PENDING);
                EXPECT_FALSE(backend.IsPointCompleted(sp1));

                backend.FailUpload(sp1.value);
                EXPECT_EQ(backend.QueryUpload(sp1), UploadStatus::FAILED);
                EXPECT_TRUE(backend.IsPointCompleted(sp1));
                EXPECT_GE(listenerCalls.load(), 1u);

                // preserveContents image batch routes to GraphicsQueue and preserves timeline ordering.
                const auto    stg2 = std::get<UploadStaging>(backend.AcquireUploadStaging(1024u, 256u));
                UploadCommand cmd2{};
                cmd2.kind             = UploadCommandKind::IMAGE;
                cmd2.stagingToken     = stg2.token;
                cmd2.byteSize         = 1024u;
                cmd2.dstImage         = img;
                cmd2.imageExtent      = Extent3D{64u, 4u, 1u};
                cmd2.rowPitch         = 256u;
                cmd2.preserveContents = true;
                const auto sp2        = std::get<SyncPoint>(backend.SubmitUploads(std::span<const UploadCommand>(&cmd2, 1u), QueueClass::TRANSFER));
                EXPECT_GT(sp2.value, sp1.value);
                backend.CompleteUploadUpTo(sp2.value);
                EXPECT_EQ(backend.QueryUpload(sp2), UploadStatus::COMPLETE);
                EXPECT_TRUE(backend.IsPointCompleted(sp2));

                const auto records = backend.GetUploadRecords();
                ASSERT_GE(records.size(), 2u);
                EXPECT_TRUE(records[0].usedCopyQueue);
                EXPECT_FALSE(records[1].usedCopyQueue);

                backend.SetAutoCompleteUploads(true);
                const uint32_t beforeExecFail = listenerCalls.load();
                backend.InjectNextUploadExecutionFailure();
                const auto    stg3 = std::get<UploadStaging>(backend.AcquireUploadStaging(64u, 256u));
                UploadCommand cmd3{};
                cmd3.kind         = UploadCommandKind::BUFFER;
                cmd3.stagingToken = stg3.token;
                cmd3.byteSize     = 64u;
                cmd3.dstBuffer    = buf;
                const auto sp3    = std::get<SyncPoint>(backend.SubmitUploads(std::span<const UploadCommand>(&cmd3, 1u), QueueClass::TRANSFER));
                EXPECT_EQ(backend.QueryUpload(sp3), UploadStatus::FAILED);
                EXPECT_TRUE(backend.IsPointCompleted(sp3));
                EXPECT_GT(listenerCalls.load(), beforeExecFail);

                backend.RemoveUploadCompletionListener(listenerId);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(buf)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
                backend.WaitIdle();
                backend.ReclaimRetired();
                ExpectZeroLiveResources(backend);
            }
        }

        // ---- 4. Fail-Fast SubmissionRejected / DEVICE_LOST & ABA Safety ----

        TEST(SimplifyRhiFailFastAndSafetyTest, SubmitRejectedReturnsTwoWayVariantAndRecoversWithoutQuarantine)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto       ctx    = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
            const auto srcBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            backend.InjectNextFrameSubmitRejected(FrameError{FrameErrorCode::SUBMIT_REJECTED, "transient reject"});
            const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec1  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot1, MakeBufferCopyGraph(1u, srcBuf, dstBuf, 128u)));
            const auto res1  = ctx->Submit(rec1);
            ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(res1));
            EXPECT_EQ(std::get<SubmissionRejected>(res1).error.code, FrameErrorCode::SUBMIT_REJECTED);
            rec1.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot1)));

            std::array<FrameCompletion, 4> completions{};
            EXPECT_EQ(ctx->PollCompleted(completions), 0u);

            const auto slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec2  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot2, MakeBufferCopyGraph(2u, srcBuf, dstBuf, 128u)));
            const auto res2  = ctx->Submit(rec2);
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(res2));
            EXPECT_EQ(ctx->PollCompleted(completions), 1u);
            EXPECT_EQ(completions[0].status, FrameCompletionStatus::COMPLETE);

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFailFastAndSafetyTest, DeviceLostFailsFastWithSubmissionRejectedAndZeroLeaksOnTeardown)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto       ctx    = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
            const auto srcBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
            const auto img    = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 16u, 16u, ImageUsageFlagBit::SAMPLED)));
            const auto smp    = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
            const auto bImg   = std::get<BindlessHandle>(backend.RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec1  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot1, MakeBufferCopyGraph(1u, srcBuf, dstBuf, 128u)));

            backend.InjectDeviceLost("simulated TDR");
            EXPECT_TRUE(backend.IsDeviceLost());

            const auto submitRes = ctx->Submit(rec1);
            ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(submitRes));
            EXPECT_EQ(std::get<SubmissionRejected>(submitRes).error.code, FrameErrorCode::DEVICE_LOST);

            const auto nextSlot = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<FrameError>(nextSlot));
            EXPECT_EQ(std::get<FrameError>(nextSlot).code, FrameErrorCode::DEVICE_LOST);

            ctx.reset();
            EXPECT_EQ(backend.GetActiveFrameContextCount(), 0u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(bImg)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(smp)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFailFastAndSafetyTest, CompileAndEncodeFailureInjectionsRecoverCleanlyOnDiscard)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto       ctx    = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
            const auto srcBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            const auto dstBuf = std::get<BufferHandle>(backend.CreateBuffer(
                MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dstBuf, CopyBufferState::COMMON)));

            backend.InjectNextCompileFailure(FrameError{FrameErrorCode::COMPILE_FAILED, "injected compile fail"});
            const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            const auto comp1 = ctx->Compile(slot1, MakeBufferCopyGraph(1u, srcBuf, dstBuf, 64u));
            ASSERT_TRUE(std::holds_alternative<FrameError>(comp1));
            EXPECT_EQ(std::get<FrameError>(comp1).code, FrameErrorCode::COMPILE_FAILED);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot1)));

            backend.InjectNextEncodeFailure(FrameError{FrameErrorCode::ENCODE_FAILED, "injected encode fail"});
            const auto slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       comp2 = ctx->Compile(slot2, MakeBufferCopyGraph(2u, srcBuf, dstBuf, 64u));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp2));
            auto       compiled2 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp2));
            const auto disp2     = ctx->Dispatch(compiled2, nullptr);
            if (const auto *ticket = std::get_if<EncodingTicket>(&disp2)) {
                const auto col2 = CollectUntilDone(*ctx, *ticket);
                EXPECT_TRUE(std::holds_alternative<EncodingFailed>(col2) || std::holds_alternative<FrameError>(col2));
            } else {
                EXPECT_TRUE(std::holds_alternative<FrameError>(disp2));
            }
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot2)));

            const auto slot3 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec3  = std::get<std::unique_ptr<RecordedFrame>>(CompileAndEncode(*ctx, slot3, MakeBufferCopyGraph(3u, srcBuf, dstBuf, 64u)));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec3)));

            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(srcBuf)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dstBuf)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFailFastAndSafetyTest, GenerationalAbaSafetyWithoutEpochAcrossResourceAndBindlessHandles)
        {
            MockRenderBackend backend{};

            // Buffer handle ABA check across slot index reuse.
            const auto b1 = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
            ASSERT_TRUE(b1.IsValid());
            ASSERT_TRUE(backend.GetBufferDesc(b1).has_value());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(b1)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(b1)));
            backend.ReclaimRetired();

            std::vector<BufferHandle> allocatedBuffers;
            BufferHandle              reusedBuf{};
            for (uint32_t i = 0; i < 64u; ++i) {
                const auto candidate = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY)));
                allocatedBuffers.push_back(candidate);
                if (candidate.index == b1.index) {
                    reusedBuf = candidate;
                    break;
                }
            }
            ASSERT_TRUE(reusedBuf.IsValid());
            EXPECT_EQ(reusedBuf.index, b1.index);
            EXPECT_GT(reusedBuf.generation, b1.generation);
            EXPECT_NE(reusedBuf, b1);

            EXPECT_FALSE(backend.GetBufferDesc(b1).has_value());
            const auto dummyBytes = MakePatternBytes(16u, 0x01u);
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.WriteHostBuffer(b1, 0u, AsConstByteSpan(dummyBytes))));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(b1)));
            const auto liveDesc = backend.GetBufferDesc(reusedBuf);
            ASSERT_TRUE(liveDesc.has_value());
            EXPECT_EQ(liveDesc->size, 256u);

            // Image, Sampler, and Bindless ABA check without epoch.
            const auto img1 = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 16u, 16u, ImageUsageFlagBit::SAMPLED)));
            const auto smp1 = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
            const auto bl1  = std::get<BindlessHandle>(backend.RegisterBindlessImage(img1, BindlessResourceKind::SAMPLED_IMAGE));
            ASSERT_TRUE(bl1.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(bl1)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(bl1)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(smp1)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img1)));
            backend.ReclaimRetired();

            const auto img2 = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 32u, 32u, ImageUsageFlagBit::SAMPLED)));
            const auto smp2 = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
            const auto bl2  = std::get<BindlessHandle>(backend.RegisterBindlessImage(img2, BindlessResourceKind::SAMPLED_IMAGE));
            EXPECT_FALSE(backend.GetImageDesc(img1).has_value());
            EXPECT_FALSE(backend.GetSamplerDesc(smp1).has_value());
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyImage(img1)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroySampler(smp1)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(bl1)));
            EXPECT_TRUE(backend.GetImageDesc(img2).has_value());
            EXPECT_TRUE(backend.GetSamplerDesc(smp2).has_value());
            if (bl2.index == bl1.index) {
                EXPECT_GT(bl2.generation, bl1.generation);
            }

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(bl2)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(smp2)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img2)));
            for (const auto h : allocatedBuffers) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(h)));
            }
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiFailFastAndSafetyTest, BindlessFailClosedValidationAndForceDisable)
        {
            {
                MockRenderBackend backend{};
                const auto        nonStorageBuf = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::VERTEX, MemoryType::GPU_ONLY)));
                const auto        storageBuf    = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY)));
                const auto        nonSampledImg = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::TRANSFER_DST)));

                EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(nonStorageBuf, BindlessResourceKind::STORAGE_BUFFER)));
                EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 512u, 64u)));
                EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(nonSampledImg, BindlessResourceKind::SAMPLED_IMAGE)));
                EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(BindlessHandle{})));

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(nonStorageBuf)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(storageBuf)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(nonSampledImg)));
                backend.WaitIdle();
                backend.ReclaimRetired();
                ExpectZeroLiveResources(backend);
            }

            {
                MockRenderBackendConfig cfg{};
                cfg.forceDisableBindless = true;
                MockRenderBackend backend(cfg);
                EXPECT_EQ(backend.GetCapabilities().bindless, BindlessCapability::NONE);

                const auto img = std::get<ImageHandle>(backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::SAMPLED)));
                const auto reg = backend.RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE);
                ASSERT_TRUE(std::holds_alternative<FrameError>(reg));
                EXPECT_EQ(std::get<FrameError>(reg).code, FrameErrorCode::UNSUPPORTED);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
                backend.WaitIdle();
                backend.ReclaimRetired();
                ExpectZeroLiveResources(backend);
            }
        }

        TEST(SimplifyRhiFailFastAndSafetyTest, SurfaceOwnershipRejectsForeignFrameContext)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto ctxA = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));
            auto ctxB = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));

            int                dummyWindow = 0;
            BackendSurfaceDesc surfDesc{};
            surfDesc.windowHandle = &dummyWindow;
            surfDesc.width        = 64u;
            surfDesc.height       = 64u;
            surfDesc.imageCount   = 3u;
            const auto surfRes    = backend.CreateSurface(surfDesc);
            ASSERT_TRUE(std::holds_alternative<SurfaceHandle>(surfRes));
            const auto surface = std::get<SurfaceHandle>(surfRes);

            const auto q0 = backend.QuerySurface(surface);
            EXPECT_EQ(q0.status, PresentationStatus::READY);
            EXPECT_EQ(q0.configuration.extent.width, 64u);
            EXPECT_EQ(q0.configuration.extent.height, 64u);

            // Context A acquires and presents first, claiming surface ownership.
            const auto acqA = backend.AcquireSurface(surface);
            ASSERT_EQ(acqA.status, PresentationStatus::READY);
            ASSERT_TRUE(acqA.acquired.image.IsValid());
            const auto slotA = std::get<BackendFrameSlot>(ctxA->BeginSlot());
            auto       recA  = std::get<std::unique_ptr<RecordedFrame>>(
                CompileAndEncode(*ctxA, slotA, MakeSurfacePresentGraph(1u, surface, acqA.acquired)));
            const SurfacePresentItem presentA{surface, acqA.acquired.acquireSerial};
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctxA->Submit(recA, std::span<const SurfacePresentItem>(&presentA, 1u))));

            // Foreign Context B attempting to present the same surface must fail explicitly.
            const auto acqB = backend.AcquireSurface(surface);
            ASSERT_TRUE(acqB.acquired.image.IsValid());
            const auto slotB           = std::get<BackendFrameSlot>(ctxB->BeginSlot());
            auto       recBRes         = CompileAndEncode(*ctxB, slotB, MakeSurfacePresentGraph(2u, surface, acqB.acquired));
            bool       foreignRejected = std::holds_alternative<FrameError>(recBRes);
            if (auto *recB = std::get_if<std::unique_ptr<RecordedFrame>>(&recBRes)) {
                const SurfacePresentItem presentB{surface, acqB.acquired.acquireSerial};
                const auto               subB = ctxB->Submit(*recB, std::span<const SurfacePresentItem>(&presentB, 1u));
                foreignRejected               = std::holds_alternative<SubmissionRejected>(subB);
            }
            EXPECT_TRUE(foreignRejected);
            recBRes = FrameError{};
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctxB->Discard(slotB)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.AbandonSurface(surface, acqB.acquired.acquireSerial)));

            ctxA->WaitIdle();
            std::array<FrameCompletion, 4> completionsA{};
            (void)ctxA->PollCompleted(completionsA);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.ResizeSurface(surface, 128u, 128u)));
            const auto q1 = backend.QuerySurface(surface);
            EXPECT_EQ(q1.configuration.extent.width, 128u);
            EXPECT_EQ(q1.configuration.extent.height, 128u);
            EXPECT_GT(q1.configuration.revision, q0.configuration.revision);

            ctxA.reset();
            ctxB.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySurface(surface)));
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        // ---- 5. Multi-Context & Multi-Thread Concurrency Stress ----

        TEST(SimplifyRhiConcurrencyTest, MultiContextExecutionConcurrentResourcesUploadsListenersAndRetire)
        {
            MockRenderBackendConfig config{};
            config.maxFrameContexts     = 4u;
            config.autoCompleteOnSubmit = true;
            config.autoCompleteUploads  = true;
            MockRenderBackend backend(config);

            FrameContextInit ctxInit{};
            ctxInit.inflightFrames = 3u;
            auto ctxA              = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext(ctxInit)));
            auto ctxB              = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext(ctxInit)));
            ASSERT_NE(ctxA->GetTimelineId(), ctxB->GetTimelineId());

            std::atomic<bool>     start{false};
            std::atomic<uint32_t> failures{0u};
            std::atomic<uint32_t> enqueuedRetires{0u};
            std::atomic<uint32_t> reclaimedRetires{0u};
            std::atomic<uint32_t> listenerAHits{0u};
            std::atomic<uint32_t> listenerBHits{0u};

            const auto runContextLoop = [&](IFrameContext &ctx, uint64_t graphBase, uint8_t seedBase, bool useReadbacks) {
                const auto src = backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU));
                const auto dst = backend.CreateBuffer(
                    MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY));
                if (!std::holds_alternative<BufferHandle>(src) || !std::holds_alternative<BufferHandle>(dst)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                const auto srcBuf = std::get<BufferHandle>(src);
                const auto dstBuf = std::get<BufferHandle>(dst);
                if (!std::holds_alternative<FrameOperationComplete>(ctx.TrackBuffer(dstBuf, CopyBufferState::COMMON))) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }

                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }

                std::unordered_set<uint64_t> seenSerials;
                uint64_t                     prevExpected = 0ull;
                uint32_t                     submittedCnt = 0u;

                for (uint32_t iter = 0; iter < 40u; ++iter) {
                    const auto slotRes = ctx.BeginSlot();
                    if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        break;
                    }
                    const auto     slot     = std::get<BackendFrameSlot>(slotRes);
                    const uint64_t expected = ctx.ExpectedValue(slot);
                    if (expected <= prevExpected) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    prevExpected = expected;

                    if ((iter % 5u) == 0u) {
                        if (!std::holds_alternative<FrameOperationComplete>(ctx.Discard(slot))) {
                            failures.fetch_add(1u, std::memory_order_relaxed);
                        }
                        continue;
                    }
                    if (!useReadbacks && (iter % 7u) == 0u) {
                        if (!std::holds_alternative<FrameNoWork>(ctx.Compile(slot, MakeEmptyGraph(graphBase + iter)))) {
                            failures.fetch_add(1u, std::memory_order_relaxed);
                        }
                        (void)ctx.Discard(slot);
                        continue;
                    }

                    const auto pattern = MakePatternBytes(256u, static_cast<uint8_t>(seedBase + iter));
                    if (!std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(srcBuf, 0u, AsConstByteSpan(pattern)))) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        (void)ctx.Discard(slot);
                        continue;
                    }
                    if (!std::holds_alternative<BackendUploadSlice>(ctx.AllocateFrameUpload(slot, 256u, 256u))) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }

                    auto recRes = CompileAndEncode(ctx, slot, MakeBufferCopyGraph(graphBase + iter, srcBuf, dstBuf, 256u));
                    if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        (void)ctx.Discard(slot);
                        continue;
                    }
                    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));

                    ReadbackRequest rb{};
                    rb.requestId = graphBase + iter;
                    rb.kind      = ReadbackKind::BUFFER;
                    rb.buffer    = dstBuf;
                    rb.offset    = 0u;
                    rb.size      = 256u;

                    const auto subRes = useReadbacks
                                            ? ctx.Submit(recorded, {}, std::span<const ReadbackRequest>(&rb, 1u))
                                            : ctx.Submit(recorded);
                    if (!std::holds_alternative<SubmissionAccepted>(subRes)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        (void)ctx.Discard(slot);
                        continue;
                    }
                    ++submittedCnt;

                    std::array<FrameCompletion, 8> comps{};
                    const size_t                   n = ctx.PollCompleted(comps);
                    for (size_t k = 0; k < n; ++k) {
                        if (comps[k].status != FrameCompletionStatus::COMPLETE ||
                            !seenSerials.insert(comps[k].token.serial).second) {
                            failures.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                    if (useReadbacks) {
                        const auto rbs = ctx.ConsumeReadbacks();
                        for (const auto &item : rbs) {
                            if (!item.succeeded || item.payload != pattern) {
                                failures.fetch_add(1u, std::memory_order_relaxed);
                            }
                        }
                    }
                }

                ctx.WaitIdle();
                std::array<FrameCompletion, 8> drain{};
                for (;;) {
                    const size_t n = ctx.PollCompleted(drain);
                    if (n == 0u) {
                        break;
                    }
                    for (size_t k = 0; k < n; ++k) {
                        if (!seenSerials.insert(drain[k].token.serial).second) {
                            failures.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                }
                (void)ctx.ConsumeReadbacks();
                if (seenSerials.size() != submittedCnt) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }

                (void)ctx.UntrackBuffer(dstBuf);
                (void)backend.DestroyBuffer(srcBuf);
                (void)backend.DestroyBuffer(dstBuf);
            };

            std::thread tCtxA([&]() { runContextLoop(*ctxA, 1000u, 0x10u, true); });
            std::thread tCtxB([&]() { runContextLoop(*ctxB, 2000u, 0x80u, false); });

            std::thread tResources([&]() {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (uint32_t i = 0; i < 60u; ++i) {
                    const auto b = backend.CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY));
                    const auto g = backend.CreateImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::SAMPLED));
                    const auto s = backend.CreateSampler(BackendSamplerDesc{});
                    if (!std::holds_alternative<BufferHandle>(b) || !std::holds_alternative<ImageHandle>(g) ||
                        !std::holds_alternative<SamplerHandle>(s)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }
                    const auto bh = std::get<BufferHandle>(b);
                    const auto ih = std::get<ImageHandle>(g);
                    const auto sh = std::get<SamplerHandle>(s);

                    const auto blB = backend.RegisterBindlessBuffer(bh, BindlessResourceKind::STORAGE_BUFFER);
                    const auto blI = backend.RegisterBindlessImage(ih, BindlessResourceKind::SAMPLED_IMAGE);
                    const auto blS = backend.RegisterBindlessSampler(sh);
                    if (const auto *h = std::get_if<BindlessHandle>(&blB)) {
                        (void)backend.UnregisterBindless(*h);
                    } else {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (const auto *h = std::get_if<BindlessHandle>(&blI)) {
                        (void)backend.UnregisterBindless(*h);
                    } else {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (const auto *h = std::get_if<BindlessHandle>(&blS)) {
                        (void)backend.UnregisterBindless(*h);
                    } else {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    (void)backend.DestroySampler(sh);
                    (void)backend.DestroyImage(ih);
                    (void)backend.DestroyBuffer(bh);
                }
            });

            const auto runUploadLoop = [&](QueueClass qClass, std::atomic<uint32_t> &hits) {
                const auto dst = backend.CreateBuffer(MakeBufferDesc(512u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY));
                if (!std::holds_alternative<BufferHandle>(dst)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                const auto     dstBuf     = std::get<BufferHandle>(dst);
                const uint64_t listenerId = backend.AddUploadCompletionListener([&hits]() { hits.fetch_add(1u, std::memory_order_relaxed); });

                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }

                for (uint32_t i = 0; i < 40u; ++i) {
                    const auto stgRes = backend.AcquireUploadStaging(256u, 256u);
                    if (!std::holds_alternative<UploadStaging>(stgRes)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }
                    const auto stg = std::get<UploadStaging>(stgRes);
                    std::memset(stg.cpuPtr, static_cast<int>(i & 0xFFu), 256u);
                    UploadCommand cmd{};
                    cmd.kind         = UploadCommandKind::BUFFER;
                    cmd.stagingToken = stg.token;
                    cmd.byteSize     = 256u;
                    cmd.dstBuffer    = dstBuf;
                    const auto sp    = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), qClass);
                    if (!std::holds_alternative<SyncPoint>(sp) || backend.QueryUpload(std::get<SyncPoint>(sp)) != UploadStatus::COMPLETE) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                backend.RemoveUploadCompletionListener(listenerId);
                (void)backend.DestroyBuffer(dstBuf);
            };

            std::thread tUploadTransfer([&]() { runUploadLoop(QueueClass::TRANSFER, listenerAHits); });
            std::thread tUploadGraphics([&]() { runUploadLoop(QueueClass::GRAPHICS, listenerBHits); });

            std::thread tRetire([&]() {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (uint32_t i = 0; i < 60u; ++i) {
                    const auto rs = backend.CaptureRetireSet();
                    enqueuedRetires.fetch_add(1u, std::memory_order_relaxed);
                    backend.EnqueueRetire(rs, [&backend, &reclaimedRetires]() {
                        (void)backend.CaptureRetireSet();
                        reclaimedRetires.fetch_add(1u, std::memory_order_relaxed);
                    });
                    (void)backend.ReclaimRetired();
                }
            });

            start.store(true, std::memory_order_release);
            tCtxA.join();
            tCtxB.join();
            tResources.join();
            tUploadTransfer.join();
            tUploadGraphics.join();
            tRetire.join();

            ctxA.reset();
            ctxB.reset();
            backend.WaitIdle();
            while (backend.ReclaimRetired() > 0u) {
            }

            EXPECT_EQ(failures.load(), 0u);
            EXPECT_GE(listenerAHits.load(), 40u);
            EXPECT_GE(listenerBHits.load(), 40u);
            EXPECT_EQ(reclaimedRetires.load(), enqueuedRetires.load());
            EXPECT_EQ(backend.GetActiveFrameContextCount(), 0u);
            EXPECT_EQ(backend.GetTotalUploadCopyBytes(), backend.GetTotalUploadPayloadBytes());
            ExpectZeroLiveResources(backend);
        }

        // ---- 6. RenderWorkerPool::Wrap Zero-RTTI, Pool Rebuild & Parallel Cancel ----

        TEST(SimplifyRhiWorkerPoolTest, WrapEnforcesZeroRttiPointerIdentityAndArgumentBounds)
        {
            sky::ThreadPool                                 defaultPool(2u);
            RenderWorkerContext                             foreign0{};
            RenderWorkerContext                             foreign1{};
            const std::array<RenderWorkerContext *const, 2> foreignSpan = {&foreign0, &foreign1};
            EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(defaultPool, 1u, foreignSpan)));

            std::optional<sky::ThreadPool>     poolStorage;
            std::vector<RenderWorkerContext *> rawContexts;
            const auto                         validRes = RebuildWrappedWorkerPool(poolStorage, rawContexts, 2u, 1u);
            ASSERT_TRUE(std::holds_alternative<RenderWorkerPool>(validRes));
            const auto &wrapped = std::get<RenderWorkerPool>(validRes);
            EXPECT_EQ(&wrapped.Get(), &(*poolStorage));
            EXPECT_EQ(wrapped.GetWorkerCount(), 2u);
            EXPECT_EQ(wrapped.GetGeneration(), 1ull);
            EXPECT_EQ(rawContexts[0]->workerIndex, 0u);
            EXPECT_EQ(rawContexts[1]->workerIndex, 1u);
            EXPECT_EQ(rawContexts[0]->poolGeneration, 1ull);
            EXPECT_EQ(rawContexts[1]->poolGeneration, 1ull);

            EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(*poolStorage, 0u, rawContexts)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(*poolStorage, 2u, {})));

            const std::array<RenderWorkerContext *const, 2> withNull = {rawContexts[0], nullptr};
            EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(*poolStorage, 2u, withNull)));

            const std::array<RenderWorkerContext *const, 2> swapped = {rawContexts[1], rawContexts[0]};
            EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(*poolStorage, 2u, swapped)));

            const std::array<RenderWorkerContext *const, 2> withForeign = {rawContexts[0], &foreign1};
            EXPECT_TRUE(std::holds_alternative<FrameError>(RenderWorkerPool::Wrap(*poolStorage, 2u, withForeign)));
        }

        TEST(SimplifyRhiWorkerPoolTest, ParallelDispatchAcrossSameAddressPoolRebuildWithIncrementedGeneration)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));

            constexpr uint32_t                                 kPassCount = 4u;
            constexpr uint64_t                                 kCopyBytes = 256u;
            std::vector<std::pair<BufferHandle, BufferHandle>> pairs;
            std::vector<std::vector<uint8_t>>                  expectedPatterns;
            pairs.reserve(kPassCount);
            expectedPatterns.reserve(kPassCount);

            for (uint32_t i = 0; i < kPassCount; ++i) {
                const auto src = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(kCopyBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
                const auto dst = std::get<BufferHandle>(backend.CreateBuffer(
                    MakeBufferDesc(kCopyBytes, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dst, CopyBufferState::COMMON)));
                pairs.emplace_back(src, dst);
                expectedPatterns.push_back(MakePatternBytes(kCopyBytes, static_cast<uint8_t>(0x20u + i * 17u)));
            }

            std::optional<sky::ThreadPool>     poolStorage;
            std::vector<RenderWorkerContext *> rawContexts;

            const auto wrap1Res = RebuildWrappedWorkerPool(poolStorage, rawContexts, 2u, 1u);
            ASSERT_TRUE(std::holds_alternative<RenderWorkerPool>(wrap1Res));
            const auto             wrapped1  = std::get<RenderWorkerPool>(wrap1Res);
            const sky::ThreadPool *firstAddr = &(*poolStorage);

            for (uint32_t i = 0; i < kPassCount; ++i) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    backend.WriteHostBuffer(pairs[i].first, 0u, AsConstByteSpan(expectedPatterns[i]))));
            }
            const auto slot1 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec1  = std::get<std::unique_ptr<RecordedFrame>>(
                CompileAndEncode(*ctx, slot1, MakeMultiBufferCopyGraph(1u, pairs, kCopyBytes), &wrapped1));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec1)));
            for (uint32_t i = 0; i < kPassCount; ++i) {
                const auto actual = backend.ReadMockBuffer(pairs[i].second);
                ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(actual));
                EXPECT_EQ(std::get<std::vector<uint8_t>>(actual), expectedPatterns[i]);
            }

            // Rebuild ThreadPool in-place at the identical memory address with incremented generation.
            const auto wrap2Res = RebuildWrappedWorkerPool(poolStorage, rawContexts, 3u, 2u);
            ASSERT_TRUE(std::holds_alternative<RenderWorkerPool>(wrap2Res));
            const auto wrapped2 = std::get<RenderWorkerPool>(wrap2Res);
            EXPECT_EQ(&(*poolStorage), firstAddr);
            EXPECT_EQ(wrapped2.GetWorkerCount(), 3u);
            EXPECT_EQ(wrapped2.GetGeneration(), 2ull);
            for (uint32_t i = 0; i < 3u; ++i) {
                EXPECT_EQ(rawContexts[i]->workerIndex, i);
                EXPECT_EQ(rawContexts[i]->poolGeneration, 2ull);
            }

            for (uint32_t i = 0; i < kPassCount; ++i) {
                expectedPatterns[i] = MakePatternBytes(kCopyBytes, static_cast<uint8_t>(0x90u + i * 19u));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    backend.WriteHostBuffer(pairs[i].first, 0u, AsConstByteSpan(expectedPatterns[i]))));
            }
            const auto slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       rec2  = std::get<std::unique_ptr<RecordedFrame>>(
                CompileAndEncode(*ctx, slot2, MakeMultiBufferCopyGraph(2u, pairs, kCopyBytes), &wrapped2));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec2)));
            for (uint32_t i = 0; i < kPassCount; ++i) {
                const auto actual = backend.ReadMockBuffer(pairs[i].second);
                ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(actual));
                EXPECT_EQ(std::get<std::vector<uint8_t>>(actual), expectedPatterns[i]);
            }

            ctx.reset();
            poolStorage.reset();
            for (const auto &[src, dst] : pairs) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(src)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dst)));
            }
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

        TEST(SimplifyRhiWorkerPoolTest, ParallelDispatchCancelDrainsWorkersAndAllowsCleanRetry)
        {
            MockRenderBackendConfig config{};
            config.autoCompleteOnSubmit = true;
            MockRenderBackend backend(config);

            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(backend.CreateFrameContext()));

            std::vector<std::pair<BufferHandle, BufferHandle>> pairs;
            for (uint32_t i = 0; i < 4u; ++i) {
                const auto src = std::get<BufferHandle>(backend.CreateBuffer(MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU)));
                const auto dst = std::get<BufferHandle>(backend.CreateBuffer(
                    MakeBufferDesc(128u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dst, CopyBufferState::COMMON)));
                pairs.emplace_back(src, dst);
            }

            std::optional<sky::ThreadPool>     poolStorage;
            std::vector<RenderWorkerContext *> rawContexts;
            const auto                         wrapRes = RebuildWrappedWorkerPool(poolStorage, rawContexts, 2u, 1u);
            ASSERT_TRUE(std::holds_alternative<RenderWorkerPool>(wrapRes));
            const auto wrapped = std::get<RenderWorkerPool>(wrapRes);

            for (uint32_t iter = 0; iter < 8u; ++iter) {
                const auto slot = std::get<BackendFrameSlot>(ctx->BeginSlot());
                auto       comp = ctx->Compile(slot, MakeMultiBufferCopyGraph(100u + iter, pairs, 128u));
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp));
                auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp));
                const auto dispRes  = ctx->Dispatch(compiled, &wrapped);
                ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
                const auto ticket = std::get<EncodingTicket>(dispRes);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Cancel(ticket)));
                const auto colAfterCancel = ctx->TryCollect(ticket);
                EXPECT_FALSE(std::holds_alternative<FramePending>(colAfterCancel));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
            }

            const auto pattern = MakePatternBytes(128u, 0xCCu);
            for (const auto &[src, dst] : pairs) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(src, 0u, AsConstByteSpan(pattern))));
                (void)dst;
            }
            const auto finalSlot = std::get<BackendFrameSlot>(ctx->BeginSlot());
            auto       finalRec  = std::get<std::unique_ptr<RecordedFrame>>(
                CompileAndEncode(*ctx, finalSlot, MakeMultiBufferCopyGraph(200u, pairs, 128u), &wrapped));
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(finalRec)));

            for (const auto &[src, dst] : pairs) {
                const auto actual = backend.ReadMockBuffer(dst);
                ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(actual));
                EXPECT_EQ(std::get<std::vector<uint8_t>>(actual), pattern);
                (void)src;
            }

            ctx.reset();
            poolStorage.reset();
            for (const auto &[src, dst] : pairs) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(src)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dst)));
            }
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveResources(backend);
        }

    } // namespace
} // namespace sky::aurora
