// Blind native GPU contract tests for L1 Aurora RHI deduplication and native readbacks (dedup-aurora-rhi).

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>
#include <aurora/rhi/VulkanConfig.h>
#include <core/platform/Platform.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {
    namespace {

        enum class NativeMode : uint8_t {
#if !defined(SKY_PLATFORM_IOS)
            VULKAN_DEFAULT = 0,
            VULKAN_SYNC1_RP2,
#endif
#if defined(SKY_PLATFORM_WINDOWS)
            DX12,
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
            METAL,
#endif
        };

        const char *NativeModeName(NativeMode mode) noexcept
        {
            switch (mode) {
#if !defined(SKY_PLATFORM_IOS)
            case NativeMode::VULKAN_DEFAULT: return "VulkanDefault";
            case NativeMode::VULKAN_SYNC1_RP2: return "VulkanSync1RP2";
#endif
#if defined(SKY_PLATFORM_WINDOWS)
            case NativeMode::DX12: return "DX12";
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
            case NativeMode::METAL: return "Metal";
#endif
            }
            return "Unknown";
        }

        Instance::Descriptor MakeInstanceDesc(NativeMode mode)
        {
            Instance::Descriptor desc{};
            desc.appName          = "DedupRhiNativeGpuBlindTest";
            desc.engineName       = "SkyEngine";
            desc.enableDebugLayer = true;
            switch (mode) {
#if !defined(SKY_PLATFORM_IOS)
            case NativeMode::VULKAN_DEFAULT:
                desc.api                          = API::VULKAN;
                desc.vulkan.dynamicRendering      = true;
                desc.vulkan.allowSynchronization2 = true;
                break;
            case NativeMode::VULKAN_SYNC1_RP2:
                desc.api                          = API::VULKAN;
                desc.vulkan.dynamicRendering      = false;
                desc.vulkan.allowSynchronization2 = false;
                break;
#endif
#if defined(SKY_PLATFORM_WINDOWS)
            case NativeMode::DX12:
                desc.api = API::DX12;
                break;
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
            case NativeMode::METAL:
                desc.api = API::METAL;
                break;
#endif
            }
            return desc;
        }

        BackendBufferDesc MakeBufferDesc(uint64_t size, BufferUsageFlags usage, MemoryType memory, const char *name = nullptr) noexcept
        {
            BackendBufferDesc desc{};
            desc.size      = size;
            desc.usage     = usage;
            desc.memory    = memory;
            desc.debugName = name;
            return desc;
        }

        BackendImageDesc MakeImageDesc(PixelFormat     format,
                                       uint32_t        width,
                                       uint32_t        height,
                                       ImageUsageFlags usage,
                                       SampleCount     samples = SampleCount::X1,
                                       const char     *name    = nullptr) noexcept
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
            desc.debugName   = name;
            return desc;
        }

        std::vector<uint8_t> MakePatternBytes(size_t count, uint8_t seed)
        {
            std::vector<uint8_t> out(count);
            for (size_t i = 0; i < count; ++i) {
                out[i] = static_cast<uint8_t>((static_cast<size_t>(seed) + i * 37u + (i >> 3u)) & 0xFFu);
            }
            return out;
        }

        std::span<const std::byte> AsConstByteSpan(const std::vector<uint8_t> &bytes) noexcept
        {
            return std::span<const std::byte>(reinterpret_cast<const std::byte *>(bytes.data()), bytes.size());
        }

        FrameCollectResult CollectBounded(IFrameContext &ctx, const EncodingTicket &ticket)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            for (;;) {
                auto res = ctx.TryCollect(ticket);
                if (!std::holds_alternative<FramePending>(res)) {
                    return res;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return res;
                }
                std::this_thread::yield();
            }
        }

        std::variant<FrameError, std::unique_ptr<RecordedFrame>>
        CompileAndEncodeFrame(IFrameContext &ctx, BackendFrameSlot slot, const std::shared_ptr<const FrozenFrameGraph> &graph)
        {
            auto compRes = ctx.Compile(slot, graph);
            if (const auto *err = std::get_if<FrameError>(&compRes)) {
                return *err;
            }
            if (std::holds_alternative<FrameNoWork>(compRes)) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Unexpected FrameNoWork"};
            }
            auto compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
            auto dispRes  = ctx.Dispatch(compiled, nullptr);
            if (const auto *err = std::get_if<FrameError>(&dispRes)) {
                return *err;
            }
            auto collRes = CollectBounded(ctx, std::get<EncodingTicket>(dispRes));
            if (auto *recorded = std::get_if<std::unique_ptr<RecordedFrame>>(&collRes)) {
                return std::move(*recorded);
            }
            if (const auto *err = std::get_if<FrameError>(&collRes)) {
                return *err;
            }
            if (const auto *failed = std::get_if<EncodingFailed>(&collRes)) {
                return failed->error;
            }
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Encode did not yield RecordedFrame"};
        }

        const CompletedReadback *FindReadback(const std::vector<CompletedReadback> &items, uint64_t requestId) noexcept
        {
            for (const auto &item : items) {
                if (item.requestId == requestId) {
                    return &item;
                }
            }
            return nullptr;
        }

        std::shared_ptr<const FrozenFrameGraph> MakeBufferCopyGraph(uint64_t        graphId,
                                                                    BufferHandle    src,
                                                                    uint64_t        srcSize,
                                                                    CopyBufferState srcInitial,
                                                                    CopyBufferState srcFinal,
                                                                    BufferHandle    dst,
                                                                    uint64_t        dstSize,
                                                                    CopyBufferState dstInitial,
                                                                    CopyBufferState dstFinal,
                                                                    uint64_t        copySize)
        {
            FrameGraphData data{};

            FrameGraphBuffer srcBuf{};
            srcBuf.buffer      = src;
            srcBuf.usage       = BufferUsageFlagBit::TRANSFER_SRC;
            srcBuf.size        = srcSize;
            srcBuf.initial     = srcInitial;
            srcBuf.final       = srcFinal;
            srcBuf.initialized = true;
            data.buffers.push_back(srcBuf);

            FrameGraphBuffer dstBuf{};
            dstBuf.buffer      = dst;
            dstBuf.usage       = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
            dstBuf.size        = dstSize;
            dstBuf.initial     = dstInitial;
            dstBuf.final       = dstFinal;
            dstBuf.initialized = false;
            data.buffers.push_back(dstBuf);

            BufferCopyPass pass{};
            pass.source            = GraphBufferHandle{graphId, 0u};
            pass.destination       = GraphBufferHandle{graphId, 1u};
            pass.sourceOffset      = 0u;
            pass.destinationOffset = 0u;
            pass.size              = copySize;
            pass.sideEffect        = true;
            pass.profileLabel      = "NativeBufferCopy";
            data.passes.emplace_back(std::move(pass));
            data.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, 1u}, 0u, copySize});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        std::shared_ptr<const FrozenFrameGraph> MakeClearImageGraph(uint64_t                graphId,
                                                                    ImageHandle             img,
                                                                    const BackendImageDesc &imgDesc,
                                                                    ImageLayout             initialLayout,
                                                                    ImageLayout             finalLayout,
                                                                    const ClearValue       &clearColor)
        {
            FrameGraphData data{};

            FrameGraphImage gImg{};
            gImg.image       = img;
            gImg.descriptor  = imgDesc;
            gImg.initial     = initialLayout;
            gImg.final       = finalLayout;
            gImg.initialized = false;
            data.images.push_back(gImg);

            ClearImagePass clearPass{};
            clearPass.image        = GraphImageHandle{graphId, 0u};
            clearPass.range        = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
            clearPass.color        = clearColor;
            clearPass.sideEffect   = true;
            clearPass.profileLabel = "NativeClearImage";
            data.passes.emplace_back(std::move(clearPass));
            data.imageExports.push_back(GraphImageHandle{graphId, 0u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        std::shared_ptr<const FrozenFrameGraph> MakeCopyAndClearGraph(uint64_t                graphId,
                                                                      BufferHandle            src,
                                                                      BufferHandle            dst,
                                                                      uint64_t                copySize,
                                                                      CopyBufferState         dstInitial,
                                                                      CopyBufferState         dstFinal,
                                                                      ImageHandle             img,
                                                                      const BackendImageDesc &imgDesc,
                                                                      ImageLayout             imgInitial,
                                                                      ImageLayout             imgFinal,
                                                                      const ClearValue       &clearColor)
        {
            FrameGraphData data{};

            FrameGraphBuffer srcBuf{};
            srcBuf.buffer      = src;
            srcBuf.usage       = BufferUsageFlagBit::TRANSFER_SRC;
            srcBuf.size        = copySize;
            srcBuf.initial     = CopyBufferState::COMMON;
            srcBuf.final       = CopyBufferState::COMMON;
            srcBuf.initialized = true;
            data.buffers.push_back(srcBuf);

            FrameGraphBuffer dstBuf{};
            dstBuf.buffer      = dst;
            dstBuf.usage       = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
            dstBuf.size        = copySize;
            dstBuf.initial     = dstInitial;
            dstBuf.final       = dstFinal;
            dstBuf.initialized = false;
            data.buffers.push_back(dstBuf);

            FrameGraphImage gImg{};
            gImg.image       = img;
            gImg.descriptor  = imgDesc;
            gImg.initial     = imgInitial;
            gImg.final       = imgFinal;
            gImg.initialized = false;
            data.images.push_back(gImg);

            BufferCopyPass copyPass{};
            copyPass.source            = GraphBufferHandle{graphId, 0u};
            copyPass.destination       = GraphBufferHandle{graphId, 1u};
            copyPass.sourceOffset      = 0u;
            copyPass.destinationOffset = 0u;
            copyPass.size              = copySize;
            copyPass.sideEffect        = true;
            copyPass.profileLabel      = "NativeCopy";
            data.passes.emplace_back(std::move(copyPass));

            ClearImagePass clearPass{};
            clearPass.image        = GraphImageHandle{graphId, 0u};
            clearPass.range        = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
            clearPass.color        = clearColor;
            clearPass.sideEffect   = true;
            clearPass.profileLabel = "NativeClear";
            data.passes.emplace_back(std::move(clearPass));

            data.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, 1u}, 0u, copySize});
            data.imageExports.push_back(GraphImageHandle{graphId, 0u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        std::shared_ptr<const FrozenFrameGraph> MakeDepthResolveGraph(uint64_t                graphId,
                                                                      ImageHandle             msaaDepth,
                                                                      const BackendImageDesc &msaaDesc,
                                                                      ImageHandle             resolvedDepth,
                                                                      const BackendImageDesc &resolvedDesc)
        {
            FrameGraphData data{};

            FrameGraphImage msaaImg{};
            msaaImg.image       = msaaDepth;
            msaaImg.descriptor  = msaaDesc;
            msaaImg.initial     = ImageLayout::UNDEFINED;
            msaaImg.final       = ImageLayout::DEPTH_STENCIL_ATTACHMENT;
            msaaImg.initialized = false;
            data.images.push_back(msaaImg);

            FrameGraphImage resImg{};
            resImg.image       = resolvedDepth;
            resImg.descriptor  = resolvedDesc;
            resImg.initial     = ImageLayout::UNDEFINED;
            resImg.final       = ImageLayout::TRANSFER_SRC;
            resImg.initialized = false;
            data.images.push_back(resImg);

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
            pass.profileLabel = "BlindDepthResolve";
            data.passes.emplace_back(std::move(pass));
            data.imageExports.push_back(GraphImageHandle{graphId, 1u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        void ExpectRgbaPixelsNear(const std::vector<uint8_t> &payload,
                                  uint32_t                    width,
                                  uint32_t                    height,
                                  uint8_t                     r,
                                  uint8_t                     g,
                                  uint8_t                     b,
                                  uint8_t                     a)
        {
            ASSERT_EQ(payload.size(), static_cast<size_t>(width) * height * 4u);
            for (uint32_t y = 0u; y < height; ++y) {
                for (uint32_t x = 0u; x < width; ++x) {
                    const size_t base = (static_cast<size_t>(y) * width + x) * 4u;
                    EXPECT_NEAR(payload[base + 0u], r, 1) << "pixel(" << x << "," << y << ").r";
                    EXPECT_NEAR(payload[base + 1u], g, 1) << "pixel(" << x << "," << y << ").g";
                    EXPECT_NEAR(payload[base + 2u], b, 1) << "pixel(" << x << "," << y << ").b";
                    EXPECT_NEAR(payload[base + 3u], a, 1) << "pixel(" << x << "," << y << ").a";
                }
            }
        }

        class DedupRhiNativeGpuTest : public ::testing::TestWithParam<NativeMode> {
        protected:
            void SetUp() override
            {
                const NativeMode mode     = GetParam();
                auto             acquired = Instance::Get()->Acquire(MakeInstanceDesc(mode));
                if (const auto *err = std::get_if<GpuError>(&acquired)) {
                    if (err->code == GpuErrorCode::UNSUPPORTED) {
                        GTEST_SKIP() << NativeModeName(mode) << " is unsupported on this host";
                    }
                    FAIL() << "Instance::Acquire failed for " << NativeModeName(mode) << " (code=" << static_cast<uint32_t>(err->code) << ")";
                }
                session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
                ASSERT_NE(session, nullptr);
                ASSERT_NE(session->GetDevice(), nullptr);

                RenderBackendInit init{};
                init.transientAliasingMode = TransientAliasingMode::HEAP;
                auto bkRes                 = session->GetDevice()->CreateRenderBackend(init);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes))
                    << (std::holds_alternative<FrameError>(bkRes) ? std::get<FrameError>(bkRes).message : "unknown");
                backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
                ASSERT_NE(backend, nullptr);

                FrameContextInit fcInit{};
                fcInit.inflightFrames = 2u;
                auto ctxRes           = backend->CreateFrameContext(fcInit);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes))
                    << (std::holds_alternative<FrameError>(ctxRes) ? std::get<FrameError>(ctxRes).message : "unknown");
                frameContext = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
                ASSERT_NE(frameContext, nullptr);
            }

            void TearDown() override
            {
                if (frameContext) {
                    frameContext->SetCompletionNotify(nullptr);
                    frameContext->WaitIdle();
                    frameContext.reset();
                }
                if (backend) {
                    backend->WaitIdle();
                    for (const auto bl : ownedBindless) {
                        (void)backend->UnregisterBindless(bl);
                    }
                    for (const auto smp : ownedSamplers) {
                        (void)backend->DestroySampler(smp);
                    }
                    for (const auto img : ownedImages) {
                        (void)backend->DestroyImage(img);
                    }
                    for (const auto buf : ownedBuffers) {
                        (void)backend->DestroyBuffer(buf);
                    }
                    ownedBindless.clear();
                    ownedSamplers.clear();
                    ownedImages.clear();
                    ownedBuffers.clear();
                    backend->WaitIdle();
                    backend->ReclaimRetired();
                    backend.reset();
                }
                session.reset();
            }

            BufferHandle OwnBuffer(const BackendBufferDesc &desc)
            {
                auto res = backend->CreateBuffer(desc);
                if (!std::holds_alternative<BufferHandle>(res)) {
                    ADD_FAILURE() << "CreateBuffer failed: " << std::get<FrameError>(res).message;
                    return {};
                }
                const auto h = std::get<BufferHandle>(res);
                ownedBuffers.push_back(h);
                return h;
            }

            ImageHandle OwnImage(const BackendImageDesc &desc)
            {
                auto res = backend->CreateImage(desc);
                if (!std::holds_alternative<ImageHandle>(res)) {
                    ADD_FAILURE() << "CreateImage failed: " << std::get<FrameError>(res).message;
                    return {};
                }
                const auto h = std::get<ImageHandle>(res);
                ownedImages.push_back(h);
                return h;
            }

            SamplerHandle OwnSampler(const BackendSamplerDesc &desc)
            {
                auto res = backend->CreateSampler(desc);
                if (!std::holds_alternative<SamplerHandle>(res)) {
                    ADD_FAILURE() << "CreateSampler failed: " << std::get<FrameError>(res).message;
                    return {};
                }
                const auto h = std::get<SamplerHandle>(res);
                ownedSamplers.push_back(h);
                return h;
            }

            BackendFrameSlot BeginSlotChecked()
            {
                const auto res = frameContext->BeginSlot();
                EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(res));
                return std::holds_alternative<BackendFrameSlot>(res) ? std::get<BackendFrameSlot>(res) : BackendFrameSlot{};
            }

            FrameCompletion SubmitAndWait(std::unique_ptr<RecordedFrame> &recorded, std::span<const ReadbackRequest> readbacks = {})
            {
                const auto submitRes = frameContext->Submit(recorded, {}, readbacks);
                EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(submitRes))
                    << (std::holds_alternative<SubmissionRejected>(submitRes) ? std::get<SubmissionRejected>(submitRes).error.message : "rejected");
                frameContext->WaitIdle();
                std::array<FrameCompletion, 4> completions{};
                const size_t                   count = frameContext->PollCompleted(completions);
                EXPECT_EQ(count, 1u);
                if (count == 0u) {
                    return {};
                }
                EXPECT_EQ(completions[0].status, FrameCompletionStatus::COMPLETE);
                return completions[0];
            }

            std::unique_ptr<Instance::DeviceSession> session;
            std::unique_ptr<IRenderBackend>          backend;
            std::unique_ptr<IFrameContext>           frameContext;
            std::vector<BufferHandle>                ownedBuffers;
            std::vector<ImageHandle>                 ownedImages;
            std::vector<SamplerHandle>               ownedSamplers;
            std::vector<BindlessHandle>              ownedBindless;
        };

        // ---- 1. Single-Pass AnalyzeFrameGraph Proof Across All Native Backends ----

        TEST_P(DedupRhiNativeGpuTest, SinglePassAnalyzeFrameGraphOnCompile)
        {
            const auto srcBuf  = OwnBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "SinglePassSrc"));
            const auto dstBuf  = OwnBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "SinglePassDst"));
            const auto imgDesc = MakeImageDesc(
                PixelFormat::RGBA8_UNORM, 8u, 4u, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED, SampleCount::X1, "SinglePassImg");
            const auto img     = OwnImage(imgDesc);
            ASSERT_TRUE(srcBuf.IsValid() && dstBuf.IsValid() && img.IsValid());

            const auto pattern = MakePatternBytes(256u, 0x19u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(srcBuf, 0u, AsConstByteSpan(pattern))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(dstBuf, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));

            // Frame 1: Compile must execute AnalyzeFrameGraph strictly once (never twice).
            const auto graph1 = MakeCopyAndClearGraph(
                10u, srcBuf, dstBuf, 256u, CopyBufferState::COMMON, CopyBufferState::COMMON, img, imgDesc, ImageLayout::UNDEFINED, ImageLayout::SHADER_READ_ONLY, ClearValue(0.25f, 0.5f, 0.75f, 1.0f));
            const auto slot1Res = frameContext->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot1Res));
            const auto slot1 = std::get<BackendFrameSlot>(slot1Res);

            const uint64_t before1 = GetAnalyzeFrameGraphInvocationCount();
            auto           comp1   = frameContext->Compile(slot1, graph1);
            const uint64_t after1  = GetAnalyzeFrameGraphInvocationCount();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp1))
                << (std::holds_alternative<FrameError>(comp1) ? std::get<FrameError>(comp1).message : "no-work");
            EXPECT_EQ(after1 - before1, 1u) << "Native IFrameContext::Compile ran AnalyzeFrameGraph more than once on " << NativeModeName(GetParam());

            auto compiled1 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp1));
            auto disp1     = frameContext->Dispatch(compiled1, nullptr);
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp1));
            auto coll1 = CollectBounded(*frameContext, std::get<EncodingTicket>(disp1));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll1));
            auto rec1       = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll1));
            const auto done1 = SubmitAndWait(rec1);
            EXPECT_EQ(done1.telemetry.copyPasses, 1u);
            EXPECT_EQ(done1.telemetry.clearPasses, 1u);
            EXPECT_EQ(done1.telemetry.livePasses, 2u);

            // Frame 2: Second compile also runs AnalyzeFrameGraph strictly once.
            const auto graph2 = MakeCopyAndClearGraph(
                11u, srcBuf, dstBuf, 256u, CopyBufferState::COMMON, CopyBufferState::COMMON, img, imgDesc, ImageLayout::SHADER_READ_ONLY, ImageLayout::SHADER_READ_ONLY, ClearValue(0.5f, 0.25f, 0.75f, 1.0f));
            const auto slot2Res = frameContext->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2Res));
            const auto slot2 = std::get<BackendFrameSlot>(slot2Res);

            const uint64_t before2 = GetAnalyzeFrameGraphInvocationCount();
            auto           comp2   = frameContext->Compile(slot2, graph2);
            const uint64_t after2  = GetAnalyzeFrameGraphInvocationCount();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp2));
            EXPECT_EQ(after2 - before2, 1u);
            std::get<std::unique_ptr<BackendCompiledFrame>>(comp2).reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot2)));
        }

        // ---- 2. Native Buffer Readback & Second-Frame Barrier Restoration ----

        TEST_P(DedupRhiNativeGpuTest, NativeBufferReadbackAndSecondFrameReuse)
        {
            constexpr uint64_t kBytes = 512u;
            const auto         srcBuf = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "RbBufSrc"));
            const auto         dstBuf = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "RbBufDst1"));
            const auto         dst2   = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "RbBufDst2"));
            ASSERT_TRUE(srcBuf.IsValid() && dstBuf.IsValid() && dst2.IsValid());

            const auto pattern = MakePatternBytes(static_cast<size_t>(kBytes), 0x4Du);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(srcBuf, 0u, AsConstByteSpan(pattern))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(dstBuf, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(dst2, CopyBufferState::COMMON)));

            // Frame 1: Copy src -> dstBuf ending in SHADER_READ, then read back full + unaligned sub-slice.
            const auto slot1 = BeginSlotChecked();
            ASSERT_TRUE(slot1.IsValid());
            const auto g1    = MakeBufferCopyGraph(
                20u, srcBuf, kBytes, CopyBufferState::COMMON, CopyBufferState::COMMON, dstBuf, kBytes, CopyBufferState::COMMON, CopyBufferState::SHADER_READ, kBytes);
            auto rec1Res = CompileAndEncodeFrame(*frameContext, slot1, g1);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(rec1Res))
                << std::get<FrameError>(rec1Res).message;
            auto rec1 = std::move(std::get<std::unique_ptr<RecordedFrame>>(rec1Res));

            ReadbackRequest fullRb{};
            fullRb.requestId = 101u;
            fullRb.kind      = ReadbackKind::BUFFER;
            fullRb.buffer    = dstBuf;
            fullRb.offset    = 0u;
            fullRb.size      = kBytes;

            ReadbackRequest sliceRb{};
            sliceRb.requestId = 102u;
            sliceRb.kind      = ReadbackKind::BUFFER;
            sliceRb.buffer    = dstBuf;
            sliceRb.offset    = 37u;
            sliceRb.size      = 173u;

            const std::array<ReadbackRequest, 2> rbs1 = {fullRb, sliceRb};
            (void)SubmitAndWait(rec1, rbs1);

            const auto completed1 = frameContext->ConsumeReadbacks();
            ASSERT_EQ(completed1.size(), 2u);
            const auto *rb101 = FindReadback(completed1, 101u);
            const auto *rb102 = FindReadback(completed1, 102u);
            ASSERT_NE(rb101, nullptr);
            ASSERT_NE(rb102, nullptr);
            EXPECT_TRUE(rb101->succeeded);
            EXPECT_EQ(rb101->payload, pattern);
            EXPECT_TRUE(rb102->succeeded);
            const std::vector<uint8_t> expectedSlice(pattern.begin() + 37, pattern.begin() + 37 + 173);
            EXPECT_EQ(rb102->payload, expectedSlice);
            EXPECT_TRUE(frameContext->ConsumeReadbacks().empty());

            // Frame 2: Reuse dstBuf from its post-readback restored SHADER_READ state into dst2.
            const auto slot2 = BeginSlotChecked();
            ASSERT_TRUE(slot2.IsValid());
            const auto g2    = MakeBufferCopyGraph(
                21u, dstBuf, kBytes, CopyBufferState::SHADER_READ, CopyBufferState::SHADER_READ, dst2, kBytes, CopyBufferState::COMMON, CopyBufferState::COMMON, kBytes);
            auto rec2Res = CompileAndEncodeFrame(*frameContext, slot2, g2);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(rec2Res))
                << std::get<FrameError>(rec2Res).message;
            auto rec2 = std::move(std::get<std::unique_ptr<RecordedFrame>>(rec2Res));

            ReadbackRequest rb2{};
            rb2.requestId = 103u;
            rb2.kind      = ReadbackKind::BUFFER;
            rb2.buffer    = dst2;
            rb2.offset    = 0u;
            rb2.size      = kBytes;
            (void)SubmitAndWait(rec2, std::span<const ReadbackRequest>(&rb2, 1u));

            const auto completed2 = frameContext->ConsumeReadbacks();
            ASSERT_EQ(completed2.size(), 1u);
            EXPECT_EQ(completed2[0].requestId, 103u);
            EXPECT_TRUE(completed2[0].succeeded);
            EXPECT_EQ(completed2[0].payload, pattern);
        }

        // ---- 3. Native Image Readback (Non-256-Aligned 5x3 Pitch + Per-Row Unpack + Reuse) ----

        TEST_P(DedupRhiNativeGpuTest, NativeImageReadbackNon256PitchAndSecondFrameReuse)
        {
            constexpr uint32_t kW = 5u;
            constexpr uint32_t kH = 3u;
            const auto imgDesc = MakeImageDesc(
                PixelFormat::RGBA8_UNORM,
                kW,
                kH,
                ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED,
                SampleCount::X1,
                "RbImg5x3");
            const auto img = OwnImage(imgDesc);
            ASSERT_TRUE(img.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));

            // Frame 1: ClearImagePass on 5x3 RGBA8_UNORM -> verify non-256 row pitch (lcm(256, 4) = 256) readback.
            {
                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                const auto g    = MakeClearImageGraph(
                    30u, img, imgDesc, ImageLayout::UNDEFINED, ImageLayout::SHADER_READ_ONLY, ClearValue(64.f / 255.f, 128.f / 255.f, 192.f / 255.f, 1.0f));
                auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));

                ReadbackRequest rb{};
                rb.requestId = 201u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = img;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{kW, kH, 1u};
                (void)SubmitAndWait(rec, std::span<const ReadbackRequest>(&rb, 1u));

                const auto results = frameContext->ConsumeReadbacks();
                ASSERT_EQ(results.size(), 1u);
                EXPECT_EQ(results[0].requestId, 201u);
                EXPECT_TRUE(results[0].succeeded);
                ExpectRgbaPixelsNear(results[0].payload, kW, kH, 64u, 128u, 192u, 255u);
            }

            // Frame 2: Upload distinct per-pixel RGBA rows with 0xAA row-padding poison via BufferImageCopyPass and read back.
            {
                constexpr uint32_t kAlignedPitchBytes = 256u; // lcm(256, 4)
                constexpr uint64_t kUploadBytes       = static_cast<uint64_t>(kAlignedPitchBytes) * kH;
                const auto         uploadBuf          = OwnBuffer(MakeBufferDesc(kUploadBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "RbImg5x3Upload"));
                ASSERT_TRUE(uploadBuf.IsValid());

                std::vector<uint8_t> staged(static_cast<size_t>(kUploadBytes), 0xAAu);
                std::vector<uint8_t> expectedTight(static_cast<size_t>(kW) * kH * 4u, 0u);
                for (uint32_t y = 0u; y < kH; ++y) {
                    for (uint32_t x = 0u; x < kW; ++x) {
                        const uint8_t px[4] = {
                            static_cast<uint8_t>(16u + y * 50u + x * 7u),
                            static_cast<uint8_t>(32u + y * 40u + x * 11u),
                            static_cast<uint8_t>(48u + y * 30u + x * 13u),
                            static_cast<uint8_t>(255u - y * 10u - x * 3u),
                        };
                        std::memcpy(staged.data() + static_cast<size_t>(y) * kAlignedPitchBytes + static_cast<size_t>(x) * 4u, px, 4u);
                        std::memcpy(expectedTight.data() + (static_cast<size_t>(y) * kW + x) * 4u, px, 4u);
                    }
                }
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(uploadBuf, 0u, AsConstByteSpan(staged))));

                constexpr uint64_t kGraphId = 31u;
                FrameGraphData     data{};

                FrameGraphBuffer gBuf{};
                gBuf.buffer      = uploadBuf;
                gBuf.usage       = BufferUsageFlagBit::TRANSFER_SRC;
                gBuf.size        = kUploadBytes;
                gBuf.initial     = CopyBufferState::COMMON;
                gBuf.final       = CopyBufferState::COMMON;
                gBuf.initialized = true;
                data.buffers.push_back(gBuf);

                FrameGraphImage gImg{};
                gImg.image       = img;
                gImg.descriptor  = imgDesc;
                gImg.initial     = ImageLayout::SHADER_READ_ONLY;
                gImg.final       = ImageLayout::SHADER_READ_ONLY;
                gImg.initialized = false;
                data.images.push_back(gImg);

                BufferImageCopyPass copyPass{};
                copyPass.buffer                   = GraphBufferHandle{kGraphId, 0u};
                copyPass.image                    = GraphImageHandle{kGraphId, 0u};
                copyPass.direction                = ImageCopyDirection::BUFFER_TO_IMAGE;
                copyPass.region.bufferOffset      = 0u;
                copyPass.region.bufferRowLength   = kAlignedPitchBytes / 4u;
                copyPass.region.bufferImageHeight = kH;
                copyPass.region.subRange          = ImageSubRangeLayers{0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                copyPass.region.imageOffset       = Offset3D{0, 0, 0};
                copyPass.region.imageExtent       = Extent3D{kW, kH, 1u};
                copyPass.sideEffect               = true;
                copyPass.profileLabel             = "UploadDistinct5x3";
                data.passes.emplace_back(std::move(copyPass));
                data.imageExports.push_back(GraphImageHandle{kGraphId, 0u});

                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                auto       recRes = CompileAndEncodeFrame(*frameContext, slot, std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));

                ReadbackRequest rb{};
                rb.requestId = 202u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = img;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{kW, kH, 1u};
                (void)SubmitAndWait(rec, std::span<const ReadbackRequest>(&rb, 1u));

                const auto results = frameContext->ConsumeReadbacks();
                ASSERT_EQ(results.size(), 1u);
                EXPECT_EQ(results[0].requestId, 202u);
                EXPECT_TRUE(results[0].succeeded);
                EXPECT_EQ(results[0].payload, expectedTight);
            }

            // Frame 3: Clean second-frame ClearImagePass reuse from restored SHADER_READ_ONLY state.
            {
                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                const auto g    = MakeClearImageGraph(
                    32u, img, imgDesc, ImageLayout::SHADER_READ_ONLY, ImageLayout::SHADER_READ_ONLY, ClearValue(1.0f, 64.f / 255.f, 32.f / 255.f, 1.0f));
                auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));

                ReadbackRequest rb{};
                rb.requestId = 203u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = img;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{kW, kH, 1u};
                (void)SubmitAndWait(rec, std::span<const ReadbackRequest>(&rb, 1u));

                const auto results = frameContext->ConsumeReadbacks();
                ASSERT_EQ(results.size(), 1u);
                EXPECT_TRUE(results[0].succeeded);
                ExpectRgbaPixelsNear(results[0].payload, kW, kH, 255u, 64u, 32u, 255u);
            }
        }

        // ---- 4. Unreferenced Persistent Resource Readback Fallback ----

        TEST_P(DedupRhiNativeGpuTest, UnreferencedPersistentResourceReadbackFallback)
        {
            constexpr uint32_t kW     = 5u;
            constexpr uint32_t kH     = 3u;
            constexpr uint64_t kBytes = 128u;

            const auto imgDesc = MakeImageDesc(
                PixelFormat::RGBA8_UNORM, kW, kH, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED, SampleCount::X1, "FallbackImg");
            const auto img     = OwnImage(imgDesc);
            const auto pSrc    = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "FallbackBufSrc"));
            const auto pDst    = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "FallbackBufDst"));
            const auto dummyS  = OwnBuffer(MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "UnrelatedSrc"));
            const auto dummyD  = OwnBuffer(MakeBufferDesc(64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "UnrelatedDst"));
            ASSERT_TRUE(img.IsValid() && pSrc.IsValid() && pDst.IsValid() && dummyS.IsValid() && dummyD.IsValid());

            const auto pattern      = MakePatternBytes(static_cast<size_t>(kBytes), 0x83u);
            const auto dummyPattern = MakePatternBytes(64u, 0x11u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(pSrc, 0u, AsConstByteSpan(pattern))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(dummyS, 0u, AsConstByteSpan(dummyPattern))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(pDst, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(dummyD, CopyBufferState::COMMON)));

            // Frame 1: Populate img (SHADER_READ_ONLY) and pDst (SHADER_READ) with NO readbacks.
            {
                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                const auto g    = MakeCopyAndClearGraph(
                    40u, pSrc, pDst, kBytes, CopyBufferState::COMMON, CopyBufferState::SHADER_READ, img, imgDesc, ImageLayout::UNDEFINED, ImageLayout::SHADER_READ_ONLY, ClearValue(200.f / 255.f, 100.f / 255.f, 50.f / 255.f, 1.0f));
                auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));
                (void)SubmitAndWait(rec);
            }

            // Frame 2: Submit unrelated graph (dummyS -> dummyD) with ReadbackRequests on unreferenced img & pDst.
            {
                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                const auto g    = MakeBufferCopyGraph(
                    41u, dummyS, 64u, CopyBufferState::COMMON, CopyBufferState::COMMON, dummyD, 64u, CopyBufferState::COMMON, CopyBufferState::COMMON, 64u);
                auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));

                ReadbackRequest imgRb{};
                imgRb.requestId = 301u;
                imgRb.kind      = ReadbackKind::IMAGE;
                imgRb.image     = img;
                imgRb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                imgRb.extent    = Extent3D{kW, kH, 1u};

                ReadbackRequest bufRb{};
                bufRb.requestId = 302u;
                bufRb.kind      = ReadbackKind::BUFFER;
                bufRb.buffer    = pDst;
                bufRb.offset    = 0u;
                bufRb.size      = kBytes;

                const std::array<ReadbackRequest, 2> rbs = {imgRb, bufRb};
                (void)SubmitAndWait(rec, rbs);

                const auto completed = frameContext->ConsumeReadbacks();
                ASSERT_EQ(completed.size(), 2u);
                const auto *rb301 = FindReadback(completed, 301u);
                const auto *rb302 = FindReadback(completed, 302u);
                ASSERT_NE(rb301, nullptr);
                ASSERT_NE(rb302, nullptr);
                EXPECT_TRUE(rb301->succeeded);
                ExpectRgbaPixelsNear(rb301->payload, kW, kH, 200u, 100u, 50u, 255u);
                EXPECT_TRUE(rb302->succeeded);
                EXPECT_EQ(rb302->payload, pattern);
            }

            // Frame 3: Re-consume img from tracked SHADER_READ_ONLY state to verify post-readback restoration.
            {
                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                const auto g    = MakeClearImageGraph(
                    42u, img, imgDesc, ImageLayout::SHADER_READ_ONLY, ImageLayout::SHADER_READ_ONLY, ClearValue(0.0f, 1.0f, 0.0f, 1.0f));
                auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));
                (void)SubmitAndWait(rec);
            }
        }

        // ---- 5. Invalid Readback Rejection Fails Closed Without GPU Crash ----

        TEST_P(DedupRhiNativeGpuTest, InvalidReadbackRequestsFailClosed)
        {
            constexpr uint64_t kBytes   = 256u;
            const auto         srcBuf   = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "InvalidRbSrc"));
            const auto         validBuf = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "InvalidRbValidBuf"));
            const auto         noSrcBuf = OwnBuffer(MakeBufferDesc(kBytes, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY, "InvalidRbNoSrcBuf"));
            const auto         validImg = OwnImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 4u, 4u, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC, SampleCount::X1, "InvalidRbValidImg"));
            const auto         noSrcImg = OwnImage(MakeImageDesc(PixelFormat::RGBA8_UNORM, 4u, 4u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X1, "InvalidRbNoSrcImg"));
            ASSERT_TRUE(srcBuf.IsValid() && validBuf.IsValid() && noSrcBuf.IsValid() && validImg.IsValid() && noSrcImg.IsValid());

            const auto pattern = MakePatternBytes(static_cast<size_t>(kBytes), 0x5Au);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(srcBuf, 0u, AsConstByteSpan(pattern))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(validBuf, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(noSrcBuf, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackImage(validImg, ImageBoundaryState{ImageLayout::UNDEFINED})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackImage(noSrcImg, ImageBoundaryState{ImageLayout::UNDEFINED})));

            auto expectRejected = [&](uint64_t graphId, const ReadbackRequest &badRb) {
                const auto slot = BeginSlotChecked();
                ASSERT_TRUE(slot.IsValid());
                const auto g    = MakeBufferCopyGraph(
                    graphId, srcBuf, kBytes, CopyBufferState::COMMON, CopyBufferState::COMMON, validBuf, kBytes, CopyBufferState::COMMON, CopyBufferState::COMMON, kBytes);
                auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes));
                auto       rec    = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));
                const auto subRes = frameContext->Submit(rec, {}, std::span<const ReadbackRequest>(&badRb, 1u));
                EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(subRes)) << "Expected rejection for requestId=" << badRb.requestId;
                rec.reset();
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
            };

            // 1. Buffer lacking TRANSFER_SRC usage.
            {
                ReadbackRequest rb{};
                rb.requestId = 401u;
                rb.kind      = ReadbackKind::BUFFER;
                rb.buffer    = noSrcBuf;
                rb.offset    = 0u;
                rb.size      = 64u;
                expectRejected(50u, rb);
            }
            // 2. Image lacking TRANSFER_SRC usage.
            {
                ReadbackRequest rb{};
                rb.requestId = 402u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = noSrcImg;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{4u, 4u, 1u};
                expectRejected(51u, rb);
            }
            // 3. Buffer out-of-range offset + size.
            {
                ReadbackRequest rb{};
                rb.requestId = 403u;
                rb.kind      = ReadbackKind::BUFFER;
                rb.buffer    = validBuf;
                rb.offset    = 200u;
                rb.size      = 100u;
                expectRejected(52u, rb);
            }
            // 4. Buffer zero size.
            {
                ReadbackRequest rb{};
                rb.requestId = 404u;
                rb.kind      = ReadbackKind::BUFFER;
                rb.buffer    = validBuf;
                rb.offset    = 0u;
                rb.size      = 0u;
                expectRejected(53u, rb);
            }
            // 5. Buffer integer overflow (offset + size wraps uint64_t).
            {
                ReadbackRequest rb{};
                rb.requestId = 405u;
                rb.kind      = ReadbackKind::BUFFER;
                rb.buffer    = validBuf;
                rb.offset    = std::numeric_limits<uint64_t>::max() - 16u;
                rb.size      = 64u;
                expectRejected(54u, rb);
            }
            // 6. Image out-of-range extent.
            {
                ReadbackRequest rb{};
                rb.requestId = 406u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = validImg;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{8u, 4u, 1u};
                expectRejected(55u, rb);
            }
            // 7. Image integer overflow extent.
            {
                ReadbackRequest rb{};
                rb.requestId = 407u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = validImg;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{std::numeric_limits<uint32_t>::max(), std::numeric_limits<uint32_t>::max(), 1u};
                expectRejected(56u, rb);
            }

            // Context remains completely healthy after rejections: valid submit + readback succeeds.
            const auto slot = BeginSlotChecked();
            ASSERT_TRUE(slot.IsValid());
            const auto g    = MakeBufferCopyGraph(
                57u, srcBuf, kBytes, CopyBufferState::COMMON, CopyBufferState::COMMON, validBuf, kBytes, CopyBufferState::COMMON, CopyBufferState::COMMON, kBytes);
            auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes));
            auto            rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));
            ReadbackRequest goodRb{};
            goodRb.requestId = 408u;
            goodRb.kind      = ReadbackKind::BUFFER;
            goodRb.buffer    = validBuf;
            goodRb.offset    = 0u;
            goodRb.size      = kBytes;
            (void)SubmitAndWait(rec, std::span<const ReadbackRequest>(&goodRb, 1u));

            const auto completed = frameContext->ConsumeReadbacks();
            ASSERT_EQ(completed.size(), 1u);
            EXPECT_EQ(completed[0].requestId, 408u);
            EXPECT_TRUE(completed[0].succeeded);
            EXPECT_EQ(completed[0].payload, pattern);
        }

        // ---- 6. Lifted UnregisterBindless Deferred Retire While In-Flight ----

        TEST_P(DedupRhiNativeGpuTest, UnregisterBindlessDeferredRetireWhileInFlight)
        {
            if (backend->GetCapabilities().bindless == BindlessCapability::NONE) {
                GTEST_SKIP() << NativeModeName(GetParam()) << " does not expose bindless on this device";
            }

            const auto imgDesc = MakeImageDesc(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_SRC, SampleCount::X1, "BindlessImg");
            const auto img     = OwnImage(imgDesc);
            const auto srcBuf  = OwnBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "BindlessSrc"));
            const auto stoBuf  = OwnBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "BindlessSto"));
            const auto smp     = OwnSampler(BackendSamplerDesc{});
            ASSERT_TRUE(img.IsValid() && srcBuf.IsValid() && stoBuf.IsValid() && smp.IsValid());

            const auto blPattern = MakePatternBytes(256u, 0x22u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(srcBuf, 0u, AsConstByteSpan(blPattern))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->TrackBuffer(stoBuf, CopyBufferState::COMMON)));

            const auto blImgRes = backend->RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE);
            const auto blBufRes = backend->RegisterBindlessBuffer(stoBuf, BindlessResourceKind::STORAGE_BUFFER, 0u, 256u);
            const auto blSmpRes = backend->RegisterBindlessSampler(smp);
            ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blImgRes)) << std::get<FrameError>(blImgRes).message;
            ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blBufRes)) << std::get<FrameError>(blBufRes).message;
            ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blSmpRes)) << std::get<FrameError>(blSmpRes).message;
            const auto blImg = std::get<BindlessHandle>(blImgRes);
            const auto blBuf = std::get<BindlessHandle>(blBufRes);
            const auto blSmp = std::get<BindlessHandle>(blSmpRes);

            // Submit a real GPU frame so a live timeline sync point is in-flight.
            const auto slot = BeginSlotChecked();
            ASSERT_TRUE(slot.IsValid());
            const auto g    = MakeCopyAndClearGraph(
                60u, srcBuf, stoBuf, 256u, CopyBufferState::COMMON, CopyBufferState::COMMON, img, imgDesc, ImageLayout::UNDEFINED, ImageLayout::SHADER_READ_ONLY, ClearValue(0.1f, 0.2f, 0.3f, 1.0f));
            auto recRes = CompileAndEncodeFrame(*frameContext, slot, g);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes));
            auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));

            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(rec)));

            // Unregister bindless handles immediately while GPU submission is in-flight.
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->UnregisterBindless(blImg)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->UnregisterBindless(blBuf)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->UnregisterBindless(blSmp)));

            // Double-unregistration must fail closed immediately.
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend->UnregisterBindless(blImg)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend->UnregisterBindless(blBuf)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend->UnregisterBindless(blSmp)));

            // Drain GPU work and reclaim deferred retire callbacks.
            frameContext->WaitIdle();
            std::array<FrameCompletion, 4> completions{};
            EXPECT_EQ(frameContext->PollCompleted(completions), 1u);
            backend->WaitIdle();
            (void)backend->ReclaimRetired();

            // Re-register fresh handles after reclamation to verify slots retired cleanly.
            const auto blImg2 = backend->RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE);
            const auto blBuf2 = backend->RegisterBindlessBuffer(stoBuf, BindlessResourceKind::STORAGE_BUFFER, 0u, 256u);
            const auto blSmp2 = backend->RegisterBindlessSampler(smp);
            ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blImg2));
            ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blBuf2));
            ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blSmp2));
            ownedBindless.push_back(std::get<BindlessHandle>(blImg2));
            ownedBindless.push_back(std::get<BindlessHandle>(blBuf2));
            ownedBindless.push_back(std::get<BindlessHandle>(blSmp2));
        }

        // ---- 7. Native forceDisable* Single-Source Overrides & Invalid Init ----

        class DedupRhiNativeOverrideTest : public ::testing::TestWithParam<NativeMode> {};

        TEST_P(DedupRhiNativeOverrideTest, ForceDisableOverridesAndInvalidRenderBackendInit)
        {
            const NativeMode mode     = GetParam();
            auto             acquired = Instance::Get()->Acquire(MakeInstanceDesc(mode));
            if (const auto *err = std::get_if<GpuError>(&acquired)) {
                if (err->code == GpuErrorCode::UNSUPPORTED) {
                    GTEST_SKIP() << NativeModeName(mode) << " is unsupported on this host";
                }
                FAIL() << "Instance::Acquire failed for " << NativeModeName(mode);
            }
            auto    session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
            Device *device  = session->GetDevice();
            ASSERT_NE(device, nullptr);
            EXPECT_FALSE(device->GetCapability().clipSpaceYDown);

            // Invalid slimmed RenderBackendInit budgets must fail cleanly.
            {
                RenderBackendInit bad{};
                bad.maxFrameContexts = 0u;
                EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(bad)));
            }
            {
                RenderBackendInit bad{};
                bad.deviceUploadRingBytes = 0u;
                EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(bad)));
            }
            {
                RenderBackendInit bad{};
                bad.persistentBindingGroupDescriptors = 0u;
                EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(bad)));
            }
            {
                RenderBackendInit bad{};
                bad.persistentSamplerTableDescriptors = 0u;
                EXPECT_TRUE(std::holds_alternative<FrameError>(device->CreateRenderBackend(bad)));
            }

            // Single-source forceDisable* overrides disable bindless, depth resolve, and residency set.
            RenderBackendInit forced{};
            forced.forceDisableBindless            = true;
            forced.forceDisableDepthStencilResolve = true;
            forced.forceDisableResidencySet        = true;
            auto bkRes                             = device->CreateRenderBackend(forced);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes))
                << (std::holds_alternative<FrameError>(bkRes) ? std::get<FrameError>(bkRes).message : "unknown");
            auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
            ASSERT_NE(backend, nullptr);

            const auto &caps = backend->GetCapabilities();
            EXPECT_EQ(caps.bindless, BindlessCapability::NONE);
            EXPECT_EQ(caps.maxBindlessResources, 0u);
            EXPECT_EQ(caps.maxBindlessSamplers, 0u);
            EXPECT_FALSE(caps.supportsDepthStencilResolve);
            EXPECT_EQ(caps.supportedDepthResolveModeMask, 0u);
            EXPECT_FALSE(caps.supportsResidencySet);

            const auto imgRes = backend->CreateImage(
                MakeImageDesc(PixelFormat::RGBA8_UNORM, 4u, 4u, ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST));
            const auto bufRes = backend->CreateBuffer(MakeBufferDesc(256u, BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY));
            const auto smpRes = backend->CreateSampler(BackendSamplerDesc{});
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes));
            ASSERT_TRUE(std::holds_alternative<SamplerHandle>(smpRes));
            const auto img = std::get<ImageHandle>(imgRes);
            const auto buf = std::get<BufferHandle>(bufRes);
            const auto smp = std::get<SamplerHandle>(smpRes);

            const auto blImgErr = backend->RegisterBindlessImage(img, BindlessResourceKind::SAMPLED_IMAGE);
            const auto blBufErr = backend->RegisterBindlessBuffer(buf, BindlessResourceKind::STORAGE_BUFFER, 0u, 256u);
            const auto blSmpErr = backend->RegisterBindlessSampler(smp);
            ASSERT_TRUE(std::holds_alternative<FrameError>(blImgErr));
            ASSERT_TRUE(std::holds_alternative<FrameError>(blBufErr));
            ASSERT_TRUE(std::holds_alternative<FrameError>(blSmpErr));
            EXPECT_EQ(std::get<FrameError>(blImgErr).code, FrameErrorCode::UNSUPPORTED);
            EXPECT_EQ(std::get<FrameError>(blBufErr).code, FrameErrorCode::UNSUPPORTED);
            EXPECT_EQ(std::get<FrameError>(blSmpErr).code, FrameErrorCode::UNSUPPORTED);

            auto ctxRes = backend->CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

            const auto msaaDesc   = MakeImageDesc(PixelFormat::D32, 8u, 8u, ImageUsageFlagBit::DEPTH_STENCIL, SampleCount::X4);
            const auto resDesc    = MakeImageDesc(PixelFormat::D32, 8u, 8u, ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC, SampleCount::X1);
            const auto msaaImgRes = backend->CreateImage(msaaDesc);
            const auto resImgRes  = backend->CreateImage(resDesc);
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(msaaImgRes));
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(resImgRes));
            const auto msaaImg = std::get<ImageHandle>(msaaImgRes);
            const auto resImg  = std::get<ImageHandle>(resImgRes);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(msaaImg, ImageBoundaryState{ImageLayout::UNDEFINED})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(resImg, ImageBoundaryState{ImageLayout::UNDEFINED})));

            const auto slotRes = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            const auto slot    = std::get<BackendFrameSlot>(slotRes);
            const auto compErr = ctx->Compile(slot, MakeDepthResolveGraph(70u, msaaImg, msaaDesc, resImg, resDesc));
            ASSERT_TRUE(std::holds_alternative<FrameError>(compErr));
            EXPECT_EQ(std::get<FrameError>(compErr).code, FrameErrorCode::UNSUPPORTED);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));

            ctx->WaitIdle();
            ctx.reset();
            (void)backend->DestroyImage(msaaImg);
            (void)backend->DestroyImage(resImg);
            (void)backend->DestroyImage(img);
            (void)backend->DestroyBuffer(buf);
            (void)backend->DestroySampler(smp);
            backend->WaitIdle();
            backend->ReclaimRetired();
            backend.reset();
            session.reset();
        }

        // ---- 8. Vulkan RenderPass2 Framebuffer Cache Invalidation via FrameObjectCache::EraseIf ----

#if !defined(SKY_PLATFORM_IOS)
        TEST(DedupRhiVulkanRenderPass2BlindTest, FramebufferInvalidationOnDestroyImageViaEraseIf)
        {
            auto acquired = Instance::Get()->Acquire(MakeInstanceDesc(NativeMode::VULKAN_SYNC1_RP2));
            if (const auto *err = std::get_if<GpuError>(&acquired)) {
                if (err->code == GpuErrorCode::UNSUPPORTED) {
                    GTEST_SKIP() << "Vulkan is unsupported on this host";
                }
                FAIL() << "Instance::Acquire(VulkanSync1RP2) failed";
            }
            auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
            ASSERT_NE(session, nullptr);
            ASSERT_NE(session->GetDevice(), nullptr);

            RenderBackendInit init{};
            auto              bkRes = session->GetDevice()->CreateRenderBackend(init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes));
            auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));

            auto ctxRes = backend->CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

            constexpr uint32_t kSize  = 16u;
            const auto         rtDesc = MakeImageDesc(
                PixelFormat::RGBA8_UNORM, kSize, kSize, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED, SampleCount::X1, "RP2Target");

            auto makeRasterClearGraph = [&](uint64_t graphId, ImageHandle target, ImageLayout initLayout, const ClearValue &clear) {
                FrameGraphData data{};
                FrameGraphImage gImg{};
                gImg.image       = target;
                gImg.descriptor  = rtDesc;
                gImg.initial     = initLayout;
                gImg.final       = ImageLayout::SHADER_READ_ONLY;
                gImg.initialized = false;
                data.images.push_back(gImg);

                FrameRasterPass pass{};
                pass.color        = GraphImageHandle{graphId, 0u};
                pass.load         = LoadOp::CLEAR;
                pass.store        = StoreOp::STORE;
                pass.clear        = clear;
                pass.sideEffect   = true;
                pass.profileLabel = "RP2RasterClear";
                data.passes.emplace_back(std::move(pass));
                data.imageExports.push_back(GraphImageHandle{graphId, 0u});
                return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
            };

            auto runRasterClearAndReadback = [&](uint64_t          graphId,
                                                 ImageHandle       target,
                                                 ImageLayout       initLayout,
                                                 const ClearValue &clear,
                                                 uint64_t          rbId,
                                                 FrameCompletion  &outCompletion,
                                                 CompletedReadback &outRb) {
                const auto slotRes = ctx->BeginSlot();
                ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
                const auto slot   = std::get<BackendFrameSlot>(slotRes);
                auto       recRes = CompileAndEncodeFrame(*ctx, slot, makeRasterClearGraph(graphId, target, initLayout, clear));
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(recRes)) << std::get<FrameError>(recRes).message;
                auto            rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(recRes));
                ReadbackRequest rb{};
                rb.requestId = rbId;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = target;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = Extent3D{kSize, kSize, 1u};
                ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(ctx->Submit(rec, {}, std::span<const ReadbackRequest>(&rb, 1u))));
                ctx->WaitIdle();
                std::array<FrameCompletion, 4> comps{};
                ASSERT_EQ(ctx->PollCompleted(comps), 1u);
                EXPECT_EQ(comps[0].status, FrameCompletionStatus::COMPLETE);
                outCompletion = comps[0];
                const auto rbs = ctx->ConsumeReadbacks();
                ASSERT_EQ(rbs.size(), 1u);
                outRb = rbs[0];
            };

            // Create rtA and populate RenderPass2 framebuffer cache.
            const auto rtARes = backend->CreateImage(rtDesc);
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(rtARes));
            const auto rtA = std::get<ImageHandle>(rtARes);
            ASSERT_TRUE(rtA.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(rtA, ImageBoundaryState{ImageLayout::UNDEFINED})));

            FrameCompletion   comp1{};
            CompletedReadback rb1{};
            runRasterClearAndReadback(80u, rtA, ImageLayout::UNDEFINED, ClearValue(64.f / 255.f, 128.f / 255.f, 192.f / 255.f, 1.0f), 501u, comp1, rb1);
            EXPECT_TRUE(rb1.succeeded);
            ExpectRgbaPixelsNear(rb1.payload, kSize, kSize, 64u, 128u, 192u, 255u);
            EXPECT_EQ(comp1.telemetry.framebufferEntries, 1u);

            // Second and third passes on rtA with identical steady layout verify framebuffer cache hit.
            FrameCompletion   comp1b{};
            CompletedReadback rb1b{};
            runRasterClearAndReadback(81u, rtA, ImageLayout::SHADER_READ_ONLY, ClearValue(32.f / 255.f, 64.f / 255.f, 96.f / 255.f, 1.0f), 502u, comp1b, rb1b);
            EXPECT_TRUE(rb1b.succeeded);
            const uint64_t hitsBefore = comp1b.telemetry.framebufferHits;

            FrameCompletion   comp1c{};
            CompletedReadback rb1c{};
            runRasterClearAndReadback(82u, rtA, ImageLayout::SHADER_READ_ONLY, ClearValue(96.f / 255.f, 128.f / 255.f, 160.f / 255.f, 1.0f), 503u, comp1c, rb1c);
            EXPECT_TRUE(rb1c.succeeded);
            EXPECT_GT(comp1c.telemetry.framebufferHits, hitsBefore);
            EXPECT_GE(comp1c.telemetry.framebufferEntries, 1u);

            // Destroy rtA + reclaim: ~VulkanImage() must invalidate rtA's cached framebuffer via FrameObjectCache::EraseIf.
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackImage(rtA)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyImage(rtA)));
            backend->WaitIdle();
            (void)backend->ReclaimRetired();

            // Create rtB with identical descriptor; cache must hold only rtB's framebuffer (entries == 1, zero stale rtA entry).
            const auto rtBRes = backend->CreateImage(rtDesc);
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(rtBRes));
            const auto rtB = std::get<ImageHandle>(rtBRes);
            ASSERT_TRUE(rtB.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(rtB, ImageBoundaryState{ImageLayout::UNDEFINED})));

            FrameCompletion   comp2{};
            CompletedReadback rb2{};
            runRasterClearAndReadback(83u, rtB, ImageLayout::UNDEFINED, ClearValue(1.0f, 64.f / 255.f, 32.f / 255.f, 1.0f), 504u, comp2, rb2);
            EXPECT_TRUE(rb2.succeeded);
            ExpectRgbaPixelsNear(rb2.payload, kSize, kSize, 255u, 64u, 32u, 255u);
            EXPECT_EQ(comp2.telemetry.framebufferEntries, 1u);

            ctx->WaitIdle();
            ctx.reset();
            (void)backend->DestroyImage(rtB);
            backend->WaitIdle();
            backend->ReclaimRetired();
            backend.reset();
            session.reset();
        }
#endif

        const std::vector<NativeMode> kAvailableModes = {
#if !defined(SKY_PLATFORM_IOS)
            NativeMode::VULKAN_DEFAULT,
            NativeMode::VULKAN_SYNC1_RP2,
#endif
#if defined(SKY_PLATFORM_WINDOWS)
            NativeMode::DX12,
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
            NativeMode::METAL,
#endif
        };

        INSTANTIATE_TEST_SUITE_P(
            AllNativeBackends,
            DedupRhiNativeGpuTest,
            ::testing::ValuesIn(kAvailableModes),
            [](const ::testing::TestParamInfo<NativeMode> &info) { return NativeModeName(info.param); });

        INSTANTIATE_TEST_SUITE_P(
            AllNativeBackends,
            DedupRhiNativeOverrideTest,
            ::testing::ValuesIn(kAvailableModes),
            [](const ::testing::TestParamInfo<NativeMode> &info) { return NativeModeName(info.param); });

    } // namespace
} // namespace sky::aurora
