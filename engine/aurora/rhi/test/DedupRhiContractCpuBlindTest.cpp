// Blind CPU contract tests for L1 Aurora RHI deduplication and Direct-Mode retirement (dedup-aurora-rhi).

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Buffer.h>
#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Fence.h>
#include <aurora/rhi/Image.h>
#include <aurora/rhi/Instance.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/Sampler.h>
#include <aurora/rhi/Semaphore.h>
#include <aurora/rhi/Shader.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/rhi/SubmissionResult.h>
#include <aurora/rhi/SubmitInfo.h>
#include <aurora/rhi/SwapChain.h>
#include <aurora/rhi/VulkanConfig.h>
#include <common/FrameObjectCache.h>
#include <common/MockRenderBackend.h>
#include <common/RhiRenderBackendBase.h>
#include <common/TimelineRingAllocator.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(__has_include)
#if __has_include(<aurora/rhi/Barrier.h>)
#error "Barrier.h must be removed"
#endif
#if __has_include(<aurora/rhi/Encoder.h>)
#error "Encoder.h must be removed"
#endif
#if __has_include(<common/FrameUploadArena.h>)
#error "FrameUploadArena.h must be removed"
#endif
#endif

namespace sky::aurora {
    namespace {

        // ---- Compile-time descriptor unification checks ----

        static_assert(std::is_same_v<BackendBufferDesc, Buffer::Descriptor>);
        static_assert(std::is_same_v<BackendImageDesc, Image::Descriptor>);
        static_assert(std::is_same_v<BackendSamplerDesc, Sampler::Descriptor>);

        template <typename T>
        concept HasDebugNameField = requires(T &d) {
            { d.debugName } -> std::same_as<const char *&>;
        };

        template <typename T>
        concept HasLegacyNameField = requires(const T &d) { d.name; };

        template <typename T>
        concept HasDefaultEquality = requires(const T &a, const T &b) {
            { a == b } -> std::same_as<bool>;
            { a != b } -> std::same_as<bool>;
        };

        static_assert(HasDebugNameField<Buffer::Descriptor>);
        static_assert(HasDebugNameField<Image::Descriptor>);
        static_assert(HasDebugNameField<BackendBufferDesc>);
        static_assert(HasDebugNameField<BackendImageDesc>);
        static_assert(!HasLegacyNameField<Buffer::Descriptor>);
        static_assert(!HasLegacyNameField<Image::Descriptor>);
        static_assert(HasDefaultEquality<Sampler::Descriptor>);
        static_assert(HasDefaultEquality<BackendSamplerDesc>);

        // ---- Compile-time slimmed RenderBackendInit checks (11 obsolete fields removed, 9 live fields present) ----

        template <typename T>
        concept HasInflightFrames = requires(const T &v) { v.inflightFrames; };
        template <typename T>
        concept HasMaxRecordingsPerSlot = requires(const T &v) { v.maxRecordingsPerSlot; };
        template <typename T>
        concept HasResourceDescriptors = requires(const T &v) { v.resourceDescriptors; };
        template <typename T>
        concept HasSamplerDescriptors = requires(const T &v) { v.samplerDescriptors; };
        template <typename T>
        concept HasDescriptorSets = requires(const T &v) { v.descriptorSets; };
        template <typename T>
        concept HasRenderTargets = requires(const T &v) { v.renderTargets; };
        template <typename T>
        concept HasUploadPageBytes = requires(const T &v) { v.uploadPageBytes; };
        template <typename T>
        concept HasMaxUploadBytes = requires(const T &v) { v.maxUploadBytes; };
        template <typename T>
        concept HasTrackedResources = requires(const T &v) { v.trackedResources; };
        template <typename T>
        concept HasTrackedImageSubresources = requires(const T &v) { v.trackedImageSubresources; };
        template <typename T>
        concept HasGpuProfiling = requires(const T &v) { v.gpuProfiling; };

        static_assert(!HasInflightFrames<RenderBackendInit>);
        static_assert(!HasMaxRecordingsPerSlot<RenderBackendInit>);
        static_assert(!HasResourceDescriptors<RenderBackendInit>);
        static_assert(!HasSamplerDescriptors<RenderBackendInit>);
        static_assert(!HasDescriptorSets<RenderBackendInit>);
        static_assert(!HasRenderTargets<RenderBackendInit>);
        static_assert(!HasUploadPageBytes<RenderBackendInit>);
        static_assert(!HasMaxUploadBytes<RenderBackendInit>);
        static_assert(!HasTrackedResources<RenderBackendInit>);
        static_assert(!HasTrackedImageSubresources<RenderBackendInit>);
        static_assert(!HasGpuProfiling<RenderBackendInit>);

        template <typename T>
        concept HasLiveRenderBackendInitFields = requires(const T &v) {
            { v.transientAliasingMode } -> std::convertible_to<TransientAliasingMode>;
            { v.maxFrameContexts } -> std::convertible_to<uint32_t>;
            { v.uploadQueuePolicy } -> std::convertible_to<UploadQueuePolicy>;
            { v.deviceUploadRingBytes } -> std::convertible_to<uint64_t>;
            { v.persistentBindingGroupDescriptors } -> std::convertible_to<uint32_t>;
            { v.persistentSamplerTableDescriptors } -> std::convertible_to<uint32_t>;
            { v.forceDisableBindless } -> std::convertible_to<bool>;
            { v.forceDisableDepthStencilResolve } -> std::convertible_to<bool>;
            { v.forceDisableResidencySet } -> std::convertible_to<bool>;
        };
        static_assert(HasLiveRenderBackendInitFields<RenderBackendInit>);

        // ---- Compile-time retired Direct-Mode symbol checks ----

        template <typename T>
        concept HasPipelineBarrier = requires { &T::PipelineBarrier; };
        template <typename T>
        concept HasCreateBlitEncoder = requires(T &c) { c.CreateBlitEncoder(); } || requires { &T::CreateBlitEncoder; };

        template <typename T>
        concept HasQueueSubmit = requires(T &q, const SubmitInfo &s) { q.Submit(s); } || requires { &T::Submit; };

        template <typename T>
        concept HasFenceReset = requires(T &f) { f.Reset(); } || requires { &T::Reset; };
        template <typename T>
        concept HasFenceIsSignaled = requires(T &f) { f.IsSignaled(); } || requires { &T::IsSignaled; };
        template <typename T>
        concept HasFenceWaitFor = requires(T &f, uint64_t t) { f.WaitFor(t); } || requires { &T::WaitFor; };
        template <typename T>
        concept HasFenceWaitAndReset = requires(T &f) { f.WaitAndReset(); } || requires { &T::WaitAndReset; };

        template <typename T>
        concept HasCommandPoolReset = requires(T &p) { p.Reset(); } || requires { &T::Reset; };

        template <typename T>
        concept HasSemaphoreWait = requires(T &s, uint64_t v, uint64_t t) { s.Wait(v, t); } || requires { &T::Wait; };
        template <typename T>
        concept HasSemaphoreGetCurrentValue =
            requires(const T &s) { s.GetCurrentValue(); } || requires { &T::GetCurrentValue; };

        template <typename T>
        concept HasInstanceInit =
            requires(T &i, const Instance::Descriptor &d) { i.Init(d); } || requires { &T::Init; };
        template <typename T>
        concept HasSessionGetEpoch = requires(const T &s) { s.GetEpoch(); } || requires { &T::GetEpoch; };

        template <typename T>
        concept HasSwapChainAcquireNextImage =
            requires(T &sc, Semaphore *s, Fence *f, uint64_t t) { sc.AcquireNextImage(s, f, t); } ||
            requires { &T::AcquireNextImage; };
        template <typename T>
        concept HasSwapChainPresent =
            requires(T &sc, uint32_t i, uint32_t n, Semaphore *const *w) { sc.Present(i, n, w); } ||
            requires { &T::Present; };
        template <typename T>
        concept HasSwapChainResize =
            requires(T &sc, uint32_t w, uint32_t h) { sc.Resize(w, h); } || requires { &T::Resize; };
        template <typename T>
        concept HasSwapChainGetStatus = requires(const T &sc) { sc.GetStatus(); } || requires { &T::GetStatus; };
        template <typename T>
        concept HasSwapChainGetSurfaceSize =
            requires(const T &sc) { sc.GetSurfaceSize(); } || requires { &T::GetSurfaceSize; };

        template <typename T>
        concept HasShaderGetUniformPlan =
            requires(const T &s, uint32_t set, uint32_t binding, const ShaderCpuSchema &cpu, std::string &err) {
                s.GetUniformPlan(set, binding, cpu, err);
            } ||
            requires(const T &s, uint32_t set, uint32_t binding, const ShaderCpuSchema &cpu, uint64_t fp, std::string &err) {
                s.GetUniformPlan(set, binding, cpu, fp, err);
            };
        template <typename T>
        concept HasShaderPackUniformData =
            requires(const T                                                 &s,
                     uint32_t                                                 set,
                     uint32_t                                                 binding,
                     std::span<const std::pair<std::string, ShaderDataValue>> values,
                     std::vector<std::byte>                                  &bytes,
                     std::string                                             &err) {
                s.PackUniformData(set, binding, values, bytes, err);
            } ||
            requires { &T::PackUniformData; };
        template <typename T>
        concept HasShaderFunctionDescDataField = requires(const T &d) { d.data; };
        template <typename T>
        concept HasValidateShaderParamStateWithShader =
            requires(const T &s, uint32_t set, const ShaderParameterTransactionState &st, std::string &err) {
                ValidateShaderParameterState(s, set, st, err);
            };

        template <typename T>
        concept HasParallelContextNum = requires(const T &d) { d.parallelContextNum; };
        template <typename T>
        concept HasSupportsRayTracing = requires(const T &c) { c.supportsRayTracing; };
        template <typename T>
        concept HasSupportsMeshShaders = requires(const T &c) { c.supportsMeshShaders; };

        template <typename T>
        concept HasClipSpaceYDown = requires(const T &c) {
            { c.clipSpaceYDown } -> std::convertible_to<bool>;
        };

        template <typename T>
        concept HasIsInternalUploadPage = requires(const T &b, BufferHandle h) {
            { b.IsInternalUploadPage(h) } noexcept -> std::same_as<bool>;
        };

        template <typename T>
        concept HasAnalyzeInvocationCounter = requires {
            { GetAnalyzeFrameGraphInvocationCount() } noexcept -> std::same_as<uint64_t>;
        };

        static_assert(!HasPipelineBarrier<CommandBuffer>);
        static_assert(!HasCreateBlitEncoder<CommandBuffer>);
        static_assert(!HasQueueSubmit<Queue>);
        static_assert(!HasFenceReset<Fence>);
        static_assert(!HasFenceIsSignaled<Fence>);
        static_assert(!HasFenceWaitFor<Fence>);
        static_assert(!HasFenceWaitAndReset<Fence>);
        static_assert(!HasCommandPoolReset<CommandPool>);
        static_assert(!HasSemaphoreWait<Semaphore>);
        static_assert(!HasSemaphoreGetCurrentValue<Semaphore>);
        static_assert(!HasInstanceInit<Instance>);
        static_assert(!HasSessionGetEpoch<Instance::DeviceSession>);
        static_assert(!HasSwapChainAcquireNextImage<SwapChain>);
        static_assert(!HasSwapChainPresent<SwapChain>);
        static_assert(!HasSwapChainResize<SwapChain>);
        static_assert(!HasSwapChainGetStatus<SwapChain>);
        static_assert(!HasSwapChainGetSurfaceSize<SwapChain>);
        static_assert(!HasShaderGetUniformPlan<Shader>);
        static_assert(!HasShaderPackUniformData<Shader>);
        static_assert(!HasShaderFunctionDescDataField<ShaderFunction::Descriptor>);
        static_assert(!HasValidateShaderParamStateWithShader<Shader>);
        static_assert(!std::is_constructible_v<ShaderParameterTransaction, const Shader &, uint32_t>);
        static_assert(!std::is_constructible_v<ShaderParameterTransaction, const Shader &, uint32_t, const ShaderParameterTransactionState &>);
        static_assert(std::is_constructible_v<ShaderParameterTransaction, const ShaderReflection &, const ShaderParameterTable &, uint32_t>);
        static_assert(!HasParallelContextNum<DeviceInit>);
        static_assert(!HasSupportsRayTracing<BackendCapabilities>);
        static_assert(!HasSupportsMeshShaders<BackendCapabilities>);

        // Positive preserved invariants & new common hooks.
        static_assert(HasClipSpaceYDown<DeviceCapability>);
        static_assert(HasIsInternalUploadPage<RhiRenderBackendBase>);
        static_assert(HasAnalyzeInvocationCounter<FrozenFrameGraph>);

        // Positive checks that checked non-direct APIs remain available.
        static_assert(requires(Queue &q, const SubmitInfo &info) {
            { q.TrySubmit(info) } noexcept -> std::same_as<QueueSubmitResult>;
        });
        static_assert(requires(Fence &f) {
            { f.Wait() } -> std::same_as<void>;
            { f.Query() } noexcept -> std::same_as<FenceQueryResult>;
            { f.TryReset() } noexcept -> std::same_as<GpuOperationResult>;
        });
        static_assert(requires(CommandPool &p) {
            { p.TryReset() } noexcept -> std::same_as<GpuOperationResult>;
        });
        static_assert(requires(Semaphore &s, uint64_t v) {
            { s.Signal(v) } -> std::same_as<void>;
            { s.GetType() } -> std::same_as<SemaphoreType>;
        });
        static_assert(requires(Instance &inst, const Instance::Descriptor &d) {
            { inst.Acquire(d) } -> std::same_as<std::variant<GpuError, std::unique_ptr<Instance::DeviceSession>>>;
        });
        static_assert(requires(const Instance::DeviceSession &s) {
            { s.GetDevice() } noexcept -> std::same_as<Device *>;
        });
        static_assert(requires(SwapChain &sc, uint64_t t, uint32_t w, uint32_t h) {
            { sc.QuerySurface() } noexcept -> std::same_as<SurfaceQueryResult>;
            { sc.TryAcquireFrame(t) } noexcept -> std::same_as<SwapChainAcquireResult>;
            { sc.TryPresentFrame(t, false) } noexcept -> std::same_as<PresentationResult>;
            { sc.TryResize(w, h) } noexcept -> std::same_as<PresentationResult>;
            { sc.TryClose() } noexcept -> std::same_as<PresentationResult>;
        });

        // ---- Runtime helpers ----

        std::shared_ptr<const FrozenFrameGraph> MakeCopyAndClearGraph(uint64_t                graphId,
                                                                      BufferHandle            src,
                                                                      BufferHandle            dst,
                                                                      uint64_t                copySize,
                                                                      ImageHandle             img,
                                                                      const BackendImageDesc &imgDesc)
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
            dstBuf.initial     = CopyBufferState::COMMON;
            dstBuf.final       = CopyBufferState::COMMON;
            dstBuf.initialized = false;
            data.buffers.push_back(dstBuf);

            FrameGraphImage gImg{};
            gImg.image       = img;
            gImg.descriptor  = imgDesc;
            gImg.initial     = ImageLayout::UNDEFINED;
            gImg.final       = ImageLayout::SHADER_READ_ONLY;
            gImg.initialized = false;
            data.images.push_back(gImg);

            BufferCopyPass copyPass{};
            copyPass.source            = GraphBufferHandle{graphId, 0u};
            copyPass.destination       = GraphBufferHandle{graphId, 1u};
            copyPass.sourceOffset      = 0u;
            copyPass.destinationOffset = 0u;
            copyPass.size              = copySize;
            copyPass.sideEffect        = true;
            copyPass.profileLabel      = "BlindCopy";
            data.passes.emplace_back(std::move(copyPass));

            ClearImagePass clearPass{};
            clearPass.image        = GraphImageHandle{graphId, 0u};
            clearPass.range        = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
            clearPass.color        = ClearValue(0.25f, 0.5f, 0.75f, 1.0f);
            clearPass.sideEffect   = true;
            clearPass.profileLabel = "BlindClear";
            data.passes.emplace_back(std::move(clearPass));

            data.exports.push_back(GraphBufferExport{GraphBufferHandle{graphId, 1u}, 0u, copySize});
            data.imageExports.push_back(GraphImageHandle{graphId, 0u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        }

        // ---- 1. Descriptor Unification & Capability Defaults ----

        TEST(DedupRhiContractCpuBlindTest, DescriptorsAndCapabilityDefaults)
        {
            const DeviceCapability cap{};
            EXPECT_FALSE(cap.clipSpaceYDown);

            BackendBufferDesc bufDesc{};
            EXPECT_EQ(bufDesc.debugName, nullptr);
            bufDesc.size      = 512u;
            bufDesc.usage     = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::STORAGE;
            bufDesc.memory    = MemoryType::GPU_ONLY;
            bufDesc.debugName = "UnifiedBuffer";
            const Buffer::Descriptor &asRhiBuf = bufDesc;
            EXPECT_EQ(asRhiBuf.size, 512u);
            EXPECT_STREQ(asRhiBuf.debugName, "UnifiedBuffer");

            BackendImageDesc imgA{};
            EXPECT_EQ(imgA.debugName, nullptr);
            imgA.imageType   = ImageType::IMAGE_2D;
            imgA.format      = PixelFormat::RGBA8_UNORM;
            imgA.extent      = Extent3D{16u, 8u, 1u};
            imgA.mipLevels   = 1u;
            imgA.arrayLayers = 1u;
            imgA.samples     = SampleCount::X1;
            imgA.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
            imgA.memory      = MemoryType::GPU_ONLY;
            imgA.debugName   = "ImgNameA";

            Image::Descriptor imgB = imgA;
            imgB.debugName         = "ImgNameB";
            EXPECT_TRUE(IsSameImageStorage(imgA, imgB));

            BackendSamplerDesc s1{};
            Sampler::Descriptor s2{};
            EXPECT_EQ(s1, s2);
            EXPECT_FALSE(s1 != s2);

            auto expectMutatedInequality = [&](auto mutate) {
                BackendSamplerDesc modified = s1;
                mutate(modified);
                EXPECT_NE(s1, modified);
                EXPECT_FALSE(s1 == modified);
            };
            expectMutatedInequality([](BackendSamplerDesc &s) { s.magFilter = Filter::NEAREST; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.minFilter = Filter::NEAREST; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.mipmapMode = MipFilter::NEAREST; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.addressModeU = WrapMode::CLAMP_TO_EDGE; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.addressModeV = WrapMode::MIRRORED_REPEAT; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.addressModeW = WrapMode::CLAMP_TO_EDGE; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.minLod = 1.0f; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.maxLod = 8.0f; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.maxAnisotropy = 4.0f; });
            expectMutatedInequality([](BackendSamplerDesc &s) { s.anisotropyEnable = true; });
        }

        // ---- 2. Slimmed RenderBackendInit Defaults & Validation ----

        TEST(DedupRhiContractCpuBlindTest, SlimmedRenderBackendInitDefaultsAndValidation)
        {
            const RenderBackendInit defaults{};
            EXPECT_EQ(defaults.transientAliasingMode, TransientAliasingMode::HEAP);
            EXPECT_EQ(defaults.maxFrameContexts, 4u);
            EXPECT_EQ(defaults.uploadQueuePolicy, UploadQueuePolicy::AUTO);
            EXPECT_EQ(defaults.deviceUploadRingBytes, 16ull * 1024ull * 1024ull);
            EXPECT_EQ(defaults.persistentBindingGroupDescriptors, 8192u);
            EXPECT_EQ(defaults.persistentSamplerTableDescriptors, 512u);
            EXPECT_FALSE(defaults.forceDisableBindless);
            EXPECT_FALSE(defaults.forceDisableDepthStencilResolve);
            EXPECT_FALSE(defaults.forceDisableResidencySet);

            EXPECT_FALSE(ValidateRenderBackendInit(defaults).has_value());

            {
                RenderBackendInit valid = defaults;
                valid.transientAliasingMode             = TransientAliasingMode::OBJECT;
                valid.uploadQueuePolicy                 = UploadQueuePolicy::FORCE_GRAPHICS;
                valid.maxFrameContexts                  = 1u;
                valid.deviceUploadRingBytes             = 4096u;
                valid.persistentBindingGroupDescriptors = 64u;
                valid.persistentSamplerTableDescriptors = 16u;
                valid.forceDisableBindless              = true;
                valid.forceDisableDepthStencilResolve   = true;
                valid.forceDisableResidencySet          = true;
                EXPECT_FALSE(ValidateRenderBackendInit(valid).has_value());
            }

            auto expectInvalid = [&](auto mutate) {
                RenderBackendInit bad = defaults;
                mutate(bad);
                const auto err = ValidateRenderBackendInit(bad);
                ASSERT_TRUE(err.has_value());
                EXPECT_EQ(err->code, FrameErrorCode::INVALID_ARGUMENT);
            };
            expectInvalid([](RenderBackendInit &i) { i.transientAliasingMode = TransientAliasingMode::END; });
            expectInvalid([](RenderBackendInit &i) { i.uploadQueuePolicy = UploadQueuePolicy::END; });
            expectInvalid([](RenderBackendInit &i) { i.maxFrameContexts = 0u; });
            expectInvalid([](RenderBackendInit &i) { i.deviceUploadRingBytes = 0u; });
            expectInvalid([](RenderBackendInit &i) { i.persistentBindingGroupDescriptors = 0u; });
            expectInvalid([](RenderBackendInit &i) { i.persistentSamplerTableDescriptors = 0u; });

            // MockRenderBackend enforces maxFrameContexts, forceDisable* overrides, and unified sampler descriptors.
            MockRenderBackendConfig cfg{};
            cfg.maxFrameContexts                = 2u;
            cfg.forceDisableBindless            = true;
            cfg.forceDisableDepthStencilResolve = true;
            cfg.forceDisableResidencySet        = true;
            MockRenderBackend backend(cfg);

            const auto &caps = backend.GetCapabilities();
            EXPECT_EQ(caps.bindless, BindlessCapability::NONE);
            EXPECT_EQ(caps.maxBindlessResources, 0u);
            EXPECT_EQ(caps.maxBindlessSamplers, 0u);
            EXPECT_FALSE(caps.supportsDepthStencilResolve);
            EXPECT_EQ(caps.supportedDepthResolveModeMask, 0u);
            EXPECT_FALSE(caps.supportsResidencySet);

            auto ctx1 = backend.CreateFrameContext();
            auto ctx2 = backend.CreateFrameContext();
            auto ctx3 = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx1));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx2));
            ASSERT_TRUE(std::holds_alternative<FrameError>(ctx3));
            EXPECT_EQ(std::get<FrameError>(ctx3).code, FrameErrorCode::OUT_OF_MEMORY);

            BackendSamplerDesc smpDesc{};
            smpDesc.minFilter     = Filter::NEAREST;
            smpDesc.addressModeU  = WrapMode::CLAMP_TO_EDGE;
            smpDesc.maxAnisotropy = 4.0f;
            const auto smpRes     = backend.CreateSampler(smpDesc);
            ASSERT_TRUE(std::holds_alternative<SamplerHandle>(smpRes));
            const auto queried = backend.GetSamplerDesc(std::get<SamplerHandle>(smpRes));
            ASSERT_TRUE(queried.has_value());
            EXPECT_EQ(*queried, smpDesc);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(std::get<SamplerHandle>(smpRes))));
        }

        // ---- 3. TimelineRingAllocator High-Density Edge Cases ----

        TEST(TimelineRingAllocatorBlindTest, InvalidArgumentsZeroCapacityAndOverflowLeaveOutUntouched)
        {
            const TimelineRingAllocation sentinel{0xDEADBEEFull, 0xCAFEBABEull, 0x12345678ull};

            // Default-constructed ring has capacity 0.
            TimelineRingAllocator ring;
            EXPECT_EQ(ring.Capacity(), 0u);
            EXPECT_EQ(ring.UsedBytes(), 0u);
            EXPECT_EQ(ring.HighWaterBytes(), 0u);
            EXPECT_TRUE(ring.Empty());

            TimelineRingAllocation out = sentinel;
            EXPECT_FALSE(ring.TryAllocate(16u, 16u, out));
            EXPECT_EQ(out.offset, sentinel.offset);
            EXPECT_EQ(out.size, sentinel.size);
            EXPECT_EQ(out.endOffset, sentinel.endOffset);

            // Explicit Init(0).
            ring.Init(0u);
            EXPECT_EQ(ring.Capacity(), 0u);
            EXPECT_TRUE(ring.Empty());
            out = sentinel;
            EXPECT_FALSE(ring.TryAllocate(1u, 1u, out));
            EXPECT_EQ(out.offset, sentinel.offset);
            EXPECT_EQ(out.size, sentinel.size);
            EXPECT_EQ(out.endOffset, sentinel.endOffset);

            // Valid capacity: test size 0, size > capacity, invalid alignments, and overflow near UINT64_MAX.
            ring.Init(1024u);
            EXPECT_EQ(ring.Capacity(), 1024u);
            EXPECT_EQ(ring.UsedBytes(), 0u);
            EXPECT_EQ(ring.HighWaterBytes(), 0u);
            EXPECT_TRUE(ring.Empty());

            auto expectFailUntouched = [&](uint64_t size, uint64_t align) {
                TimelineRingAllocation probe = sentinel;
                EXPECT_FALSE(ring.TryAllocate(size, align, probe)) << "size=" << size << " align=" << align;
                EXPECT_EQ(probe.offset, sentinel.offset);
                EXPECT_EQ(probe.size, sentinel.size);
                EXPECT_EQ(probe.endOffset, sentinel.endOffset);
            };

            expectFailUntouched(0u, 1u);
            expectFailUntouched(0u, 256u);
            expectFailUntouched(1025u, 1u);
            expectFailUntouched(std::numeric_limits<uint64_t>::max(), 1u);
            const std::array<uint64_t, 9> badAligns = {
                0u, 3u, 5u, 6u, 7u, 12u, 24u, 255u, std::numeric_limits<uint64_t>::max(),
            };
            for (const uint64_t badAlign : badAligns) {
                expectFailUntouched(16u, badAlign);
            }
            EXPECT_TRUE(ring.Empty());
            EXPECT_EQ(ring.UsedBytes(), 0u);
            EXPECT_EQ(ring.HighWaterBytes(), 0u);

            // Alignment overflow near UINT64_MAX with non-zero head.
            TimelineRingAllocation a{};
            ASSERT_TRUE(ring.TryAllocate(1u, 1u, a));
            EXPECT_EQ(a.offset, 0u);
            EXPECT_EQ(a.endOffset, 1u);
            expectFailUntouched(16u, uint64_t{1} << 63u);

            // Large-capacity overflow guard: alignedHead + size wraps UINT64_MAX.
            TimelineRingAllocator hugeRing;
            hugeRing.Init(std::numeric_limits<uint64_t>::max());
            TimelineRingAllocation h1{};
            ASSERT_TRUE(hugeRing.TryAllocate(1u, 1u, h1));
            TimelineRingAllocation overflowProbe = sentinel;
            EXPECT_FALSE(hugeRing.TryAllocate(std::numeric_limits<uint64_t>::max() - 8u, 16u, overflowProbe));
            EXPECT_EQ(overflowProbe.offset, sentinel.offset);
            EXPECT_EQ(overflowProbe.size, sentinel.size);
            EXPECT_EQ(overflowProbe.endOffset, sentinel.endOffset);

            // Aligning head near UINT64_MAX to power-of-two 2^63 must not overflow.
            overflowProbe = sentinel;
            EXPECT_FALSE(hugeRing.TryAllocate(std::numeric_limits<uint64_t>::max(), uint64_t{1} << 63u, overflowProbe));
            EXPECT_EQ(overflowProbe.offset, sentinel.offset);
            EXPECT_EQ(overflowProbe.size, sentinel.size);
            EXPECT_EQ(overflowProbe.endOffset, sentinel.endOffset);
        }

        TEST(TimelineRingAllocatorBlindTest, ExactFitAlignmentWrapAroundReclaimAndReset)
        {
            const TimelineRingAllocation sentinel{777u, 888u, 999u};

            // 1. Exact fit fills full capacity, rejects 1 more byte, then reclaims cleanly.
            TimelineRingAllocator exactRing;
            exactRing.Init(256u);
            TimelineRingAllocation full{};
            ASSERT_TRUE(exactRing.TryAllocate(256u, 256u, full));
            EXPECT_EQ(full.offset, 0u);
            EXPECT_EQ(full.size, 256u);
            EXPECT_EQ(full.endOffset, 256u);
            EXPECT_EQ(exactRing.UsedBytes(), 256u);
            EXPECT_EQ(exactRing.HighWaterBytes(), 256u);
            EXPECT_FALSE(exactRing.Empty());

            TimelineRingAllocation rejected = sentinel;
            EXPECT_FALSE(exactRing.TryAllocate(1u, 1u, rejected));
            EXPECT_EQ(rejected.offset, sentinel.offset);

            exactRing.Commit(full.endOffset, 1u);
            exactRing.Reclaim(0u);
            EXPECT_EQ(exactRing.UsedBytes(), 256u);
            EXPECT_FALSE(exactRing.Empty());

            exactRing.Reclaim(1u);
            EXPECT_EQ(exactRing.UsedBytes(), 0u);
            EXPECT_TRUE(exactRing.Empty());
            EXPECT_EQ(exactRing.HighWaterBytes(), 256u);

            // 2. Multi-allocation alignment padding and wrap-around semantics.
            TimelineRingAllocator ring;
            ring.Init(1024u);

            TimelineRingAllocation a1{};
            ASSERT_TRUE(ring.TryAllocate(13u, 1u, a1));
            EXPECT_EQ(a1.offset, 0u);
            EXPECT_EQ(a1.size, 13u);
            EXPECT_EQ(a1.endOffset, 13u);
            EXPECT_EQ(ring.UsedBytes(), 13u);

            TimelineRingAllocation a2{};
            ASSERT_TRUE(ring.TryAllocate(20u, 64u, a2));
            EXPECT_EQ(a2.offset, 64u);
            EXPECT_EQ(a2.size, 20u);
            EXPECT_EQ(a2.endOffset, 84u);
            EXPECT_EQ(ring.UsedBytes(), 84u);

            TimelineRingAllocation a3{};
            ASSERT_TRUE(ring.TryAllocate(316u, 256u, a3));
            EXPECT_EQ(a3.offset, 256u);
            EXPECT_EQ(a3.size, 316u);
            EXPECT_EQ(a3.endOffset, 572u);
            EXPECT_EQ(ring.UsedBytes(), 572u);
            EXPECT_EQ(ring.HighWaterBytes(), 572u);
            ring.Commit(a3.endOffset, 1u);

            TimelineRingAllocation a4{};
            ASSERT_TRUE(ring.TryAllocate(228u, 16u, a4));
            EXPECT_EQ(a4.offset, 576u);
            EXPECT_EQ(a4.size, 228u);
            EXPECT_EQ(a4.endOffset, 804u);
            EXPECT_EQ(ring.UsedBytes(), 804u);
            EXPECT_EQ(ring.HighWaterBytes(), 804u);
            ring.Commit(a4.endOffset, 2u);

            // Tail remaining [804, 1024) = 220 bytes; tail == 0 so wrap to [0, 300) collides with tail.
            rejected = sentinel;
            EXPECT_FALSE(ring.TryAllocate(300u, 16u, rejected));
            EXPECT_EQ(rejected.offset, sentinel.offset);
            EXPECT_EQ(rejected.size, sentinel.size);
            EXPECT_EQ(rejected.endOffset, sentinel.endOffset);

            // Reclaim ticket 1 -> tail advances to 572, in-flight is [572, 804).
            ring.Reclaim(1u);
            EXPECT_FALSE(ring.Empty());
            EXPECT_EQ(ring.UsedBytes(), 804u - 572u);

            // Wrap request 573 bytes collides with tail == 572 -> rejected.
            rejected = sentinel;
            EXPECT_FALSE(ring.TryAllocate(573u, 16u, rejected));
            EXPECT_EQ(rejected.offset, sentinel.offset);

            // Wrap request 300 bytes fits in [0, 300) below tail == 572 -> succeeds at offset 0.
            TimelineRingAllocation w1{};
            ASSERT_TRUE(ring.TryAllocate(300u, 256u, w1));
            EXPECT_EQ(w1.offset, 0u);
            EXPECT_EQ(w1.size, 300u);
            EXPECT_EQ(w1.endOffset, 300u);
            ring.Commit(w1.endOffset, 3u);
            EXPECT_EQ(ring.UsedBytes(), (1024u - 572u) + 300u);
            EXPECT_EQ(ring.HighWaterBytes(), 804u);

            // Follow-up allocation while wrapped (head = 300 < tail = 572).
            TimelineRingAllocation w2{};
            ASSERT_TRUE(ring.TryAllocate(128u, 64u, w2));
            EXPECT_EQ(w2.offset, 320u);
            EXPECT_EQ(w2.size, 128u);
            EXPECT_EQ(w2.endOffset, 448u);
            ring.Commit(w2.endOffset, 4u);
            EXPECT_EQ(ring.UsedBytes(), (1024u - 572u) + 448u);
            EXPECT_EQ(ring.HighWaterBytes(), (1024u - 572u) + 448u);

            // While wrapped (head = 448 < tail = 572), request exceeding gap [448, 572) must fail (no double-wrap).
            rejected = sentinel;
            EXPECT_FALSE(ring.TryAllocate(129u, 16u, rejected));
            EXPECT_EQ(rejected.offset, sentinel.offset);

            // Alignment push past tail when wrapped (AlignUp(448, 256) = 512, 512 + 65 = 577 > 572) must fail.
            rejected = sentinel;
            EXPECT_FALSE(ring.TryAllocate(65u, 256u, rejected));
            EXPECT_EQ(rejected.offset, sentinel.offset);

            // Partial reclaim across wrap boundary.
            ring.Reclaim(2u); // tail -> 804, head = 448
            EXPECT_FALSE(ring.Empty());
            EXPECT_EQ(ring.UsedBytes(), (1024u - 804u) + 448u);

            ring.Reclaim(3u); // tail -> 300, head = 448
            EXPECT_FALSE(ring.Empty());
            EXPECT_EQ(ring.UsedBytes(), 448u - 300u);

            ring.Reclaim(4u); // empty -> head = tail = 0
            EXPECT_TRUE(ring.Empty());
            EXPECT_EQ(ring.UsedBytes(), 0u);
            EXPECT_EQ(ring.HighWaterBytes(), (1024u - 572u) + 448u);

            // Full-capacity allocation now succeeds at offset 0, proving head = tail = 0 reset.
            TimelineRingAllocation fullAgain{};
            ASSERT_TRUE(ring.TryAllocate(1024u, 64u, fullAgain));
            EXPECT_EQ(fullAgain.offset, 0u);
            EXPECT_EQ(fullAgain.endOffset, 1024u);
            EXPECT_EQ(ring.UsedBytes(), 1024u);
            EXPECT_EQ(ring.HighWaterBytes(), 1024u);

            // Reset() clears active bytes, queue, and high-water mark while preserving capacity.
            ring.Reset();
            EXPECT_EQ(ring.Capacity(), 1024u);
            EXPECT_EQ(ring.UsedBytes(), 0u);
            EXPECT_EQ(ring.HighWaterBytes(), 0u);
            EXPECT_TRUE(ring.Empty());

            TimelineRingAllocation afterReset{};
            ASSERT_TRUE(ring.TryAllocate(1024u, 16u, afterReset));
            EXPECT_EQ(afterReset.offset, 0u);
            EXPECT_EQ(afterReset.endOffset, 1024u);
        }

        TEST(TimelineRingAllocatorBlindTest, OutOfOrderAndDuplicateTicketFifoReclaim)
        {
            TimelineRingAllocator ring;
            ring.Init(1024u);

            TimelineRingAllocation a{};
            TimelineRingAllocation b{};
            TimelineRingAllocation c{};
            TimelineRingAllocation d{};
            ASSERT_TRUE(ring.TryAllocate(256u, 16u, a));
            ring.Commit(a.endOffset, 10u);
            ASSERT_TRUE(ring.TryAllocate(256u, 16u, b));
            ring.Commit(b.endOffset, 5u); // Smaller ticket committed later in ring order.
            ASSERT_TRUE(ring.TryAllocate(256u, 16u, c));
            ring.Commit(c.endOffset, 15u);
            ASSERT_TRUE(ring.TryAllocate(256u, 16u, d));
            ring.Commit(d.endOffset, 15u); // Same ticket as c.

            EXPECT_EQ(ring.UsedBytes(), 1024u);

            // Reclaiming ticket 5 must NOT advance past earlier head-of-line ticket 10.
            ring.Reclaim(5u);
            EXPECT_EQ(ring.UsedBytes(), 1024u);
            ring.Reclaim(9u);
            EXPECT_EQ(ring.UsedBytes(), 1024u);

            // Completing ticket 10 pops both ticket 10 and queued ticket 5 in FIFO order.
            ring.Reclaim(10u);
            EXPECT_EQ(ring.UsedBytes(), 512u);
            EXPECT_FALSE(ring.Empty());

            // Completing ticket 15 pops both duplicate-ticket entries and resets head = tail = 0.
            ring.Reclaim(15u);
            EXPECT_EQ(ring.UsedBytes(), 0u);
            EXPECT_TRUE(ring.Empty());

            // Reclaim on empty ring is a safe no-op.
            ring.Reclaim(999u);
            EXPECT_TRUE(ring.Empty());
            EXPECT_EQ(ring.UsedBytes(), 0u);
        }

        // ---- 4. FrameObjectCache::EraseIf High-Density & Concurrency Tests ----

        TEST(FrameObjectCacheEraseIfBlindTest, EmptyZeroSubsetAndFullPredicateEviction)
        {
            struct Item {
                uint32_t tag = 0;
            };
            FrameObjectCache<uint32_t, Item> cache(16u);

            // Empty cache: predicate never invoked, returns 0.
            uint32_t predCalls = 0u;
            const size_t emptyEvicted = cache.EraseIf([&](const uint32_t &, const Item &) {
                ++predCalls;
                return true;
            });
            EXPECT_EQ(emptyEvicted, 0u);
            EXPECT_EQ(predCalls, 0u);
            EXPECT_EQ(cache.GetStats().entries, 0u);
            EXPECT_EQ(cache.GetStats().evictions, 0u);

            // Populate 6 items.
            uint32_t builds = 0u;
            for (uint32_t k = 1u; k <= 6u; ++k) {
                auto res = cache.Acquire(k, [&]() -> std::variant<FrameError, Item> {
                    ++builds;
                    return Item{k * 10u};
                });
                ASSERT_TRUE(std::holds_alternative<Item>(res));
            }
            EXPECT_EQ(builds, 6u);
            EXPECT_EQ(cache.GetStats().entries, 6u);

            // 0 matches leaves all entries intact.
            const size_t noneEvicted = cache.EraseIf([](const uint32_t &k, const Item &) { return k > 100u; });
            EXPECT_EQ(noneEvicted, 0u);
            EXPECT_EQ(cache.GetStats().entries, 6u);
            EXPECT_EQ(cache.GetStats().evictions, 0u);

            // Subset match inspecting both key and value: evict even keys.
            const size_t subsetEvicted =
                cache.EraseIf([](const uint32_t &k, const Item &v) { return (k % 2u == 0u) && (v.tag == k * 10u); });
            EXPECT_EQ(subsetEvicted, 3u);
            EXPECT_EQ(cache.GetStats().entries, 3u);
            EXPECT_EQ(cache.GetStats().evictions, 3u);

            // Odd keys still hit with zero factory calls; even keys miss and rebuild.
            const uint32_t buildsBeforeProbe = builds;
            for (uint32_t k : {1u, 3u, 5u}) {
                auto res = cache.Acquire(k, [&]() -> std::variant<FrameError, Item> {
                    ++builds;
                    return Item{999u};
                });
                ASSERT_TRUE(std::holds_alternative<Item>(res));
                EXPECT_EQ(std::get<Item>(res).tag, k * 10u);
            }
            EXPECT_EQ(builds, buildsBeforeProbe);

            for (uint32_t k : {2u, 4u, 6u}) {
                auto res = cache.Acquire(k, [&]() -> std::variant<FrameError, Item> {
                    ++builds;
                    return Item{k * 100u};
                });
                ASSERT_TRUE(std::holds_alternative<Item>(res));
                EXPECT_EQ(std::get<Item>(res).tag, k * 100u);
            }
            EXPECT_EQ(builds, buildsBeforeProbe + 3u);
            EXPECT_EQ(cache.GetStats().entries, 6u);

            // Full match clears all entries and updates evictions.
            const size_t fullEvicted = cache.EraseIf([](const uint32_t &, const Item &) { return true; });
            EXPECT_EQ(fullEvicted, 6u);
            EXPECT_EQ(cache.GetStats().entries, 0u);
            EXPECT_EQ(cache.GetStats().evictions, 9u);

            // Cache remains usable after full eviction.
            auto rebuilt = cache.Acquire(1u, [&]() -> std::variant<FrameError, Item> {
                ++builds;
                return Item{42u};
            });
            ASSERT_TRUE(std::holds_alternative<Item>(rebuilt));
            EXPECT_EQ(std::get<Item>(rebuilt).tag, 42u);
            EXPECT_EQ(cache.GetStats().entries, 1u);
        }

        TEST(FrameObjectCacheEraseIfBlindTest, DestroysEvictedValuesOutsideMutexLock)
        {
            struct ReentrantValue {
                std::shared_ptr<uint32_t> lifetime;
            };

            FrameObjectCache<uint32_t, ReentrantValue> cache(8u);
            std::atomic<uint32_t>                      destroyedCount{0u};
            std::atomic<uint32_t>                      statsChecks{0u};
            std::atomic<bool>                          reacquireSucceeded{false};

            auto makeValue = [&](uint32_t id, bool triggerReacquire) {
                return ReentrantValue{std::shared_ptr<uint32_t>(new uint32_t(id), [&, triggerReacquire](uint32_t *ptr) {
                    destroyedCount.fetch_add(1u, std::memory_order_relaxed);
                    // Acquire shared_lock via GetStats() inside destructor: would deadlock if EraseIf held unique_lock.
                    const auto stats = cache.GetStats();
                    if (stats.entries <= 8u) {
                        statsChecks.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (triggerReacquire) {
                        // Acquire unique_lock via Acquire() inside destructor: proves mutex is fully released.
                        auto inserted = cache.Acquire(999u, [&]() -> std::variant<FrameError, ReentrantValue> {
                            return ReentrantValue{std::make_shared<uint32_t>(999u)};
                        });
                        reacquireSucceeded.store(std::holds_alternative<ReentrantValue>(inserted), std::memory_order_relaxed);
                    }
                    delete ptr;
                })};
            };

            for (uint32_t k = 1u; k <= 4u; ++k) {
                auto acquired = cache.Acquire(k, [&]() -> std::variant<FrameError, ReentrantValue> {
                    return makeValue(k, k == 2u);
                });
                ASSERT_TRUE(std::holds_alternative<ReentrantValue>(acquired));
            }
            EXPECT_EQ(destroyedCount.load(), 0u);

            // Evict keys 2 and 4; destructor of key 2 calls GetStats() and Acquire(999u).
            const size_t evicted = cache.EraseIf([](const uint32_t &k, const ReentrantValue &) { return (k % 2u) == 0u; });
            EXPECT_EQ(evicted, 2u);
            EXPECT_EQ(destroyedCount.load(), 2u);
            EXPECT_EQ(statsChecks.load(), 2u);
            EXPECT_TRUE(reacquireSucceeded.load());

            // Remaining entries: keys 1, 3, and newly inserted 999.
            const auto stats = cache.GetStats();
            EXPECT_EQ(stats.entries, 3u);
            EXPECT_EQ(stats.evictions, 2u);
        }

        TEST(FrameObjectCacheEraseIfBlindTest, ConcurrentAcquireEraseIfAndGetStatsStress)
        {
            constexpr size_t kCapacity = 32u;
            std::atomic<int64_t> liveObjects{0};

            struct TrackedValue {
                std::shared_ptr<int> token;
            };

            FrameObjectCache<uint32_t, TrackedValue> cache(kCapacity);

            auto makeTracked = [&](uint32_t key) {
                liveObjects.fetch_add(1, std::memory_order_relaxed);
                return TrackedValue{std::shared_ptr<int>(new int(static_cast<int>(key)), [&liveObjects](int *ptr) {
                    liveObjects.fetch_sub(1, std::memory_order_relaxed);
                    delete ptr;
                })};
            };

            std::atomic<bool> stop{false};
            std::atomic<bool> invariantBroken{false};
            std::vector<std::thread> workers;

            // 3 Acquire threads contending across 64 keys with capacity 32.
            for (uint32_t t = 0u; t < 3u; ++t) {
                workers.emplace_back([&, t]() {
                    for (uint32_t i = 0u; i < 600u; ++i) {
                        const uint32_t key = (i * 7u + t * 13u) % 64u;
                        auto res = cache.Acquire(key, [&]() -> std::variant<FrameError, TrackedValue> {
                            return makeTracked(key);
                        });
                        if (!std::holds_alternative<TrackedValue>(res)) {
                            invariantBroken.store(true, std::memory_order_relaxed);
                        }
                    }
                });
            }

            // 2 EraseIf threads concurrently invalidating rotating slices.
            for (uint32_t t = 0u; t < 2u; ++t) {
                workers.emplace_back([&, t]() {
                    for (uint32_t i = 0u; i < 300u; ++i) {
                        const uint32_t bucket = (i + t) % 4u;
                        (void)cache.EraseIf([bucket](const uint32_t &k, const TrackedValue &) {
                            return (k % 4u) == bucket;
                        });
                    }
                });
            }

            // 1 Stats reader verifying capacity invariant & monotonicity.
            std::thread statsReader([&]() {
                uint64_t prevEvictions = 0u;
                while (!stop.load(std::memory_order_relaxed)) {
                    const auto s = cache.GetStats();
                    if (s.entries > kCapacity || s.evictions < prevEvictions) {
                        invariantBroken.store(true, std::memory_order_relaxed);
                    }
                    prevEvictions = s.evictions;
                    std::this_thread::yield();
                }
            });

            for (auto &w : workers) {
                w.join();
            }
            stop.store(true, std::memory_order_relaxed);
            statsReader.join();

            EXPECT_FALSE(invariantBroken.load());
            const auto finalStats = cache.GetStats();
            EXPECT_LE(finalStats.entries, kCapacity);
            EXPECT_GT(finalStats.evictions, 0u);

            cache.Clear();
            EXPECT_EQ(cache.GetStats().entries, 0u);
            EXPECT_EQ(liveObjects.load(), 0);
        }

        // ---- 5. Single-Pass AnalyzeFrameGraph Invocation Count (CPU) ----

        TEST(DedupRhiContractCpuBlindTest, AnalyzeFrameGraphInvocationCountDirectAndMockCompile)
        {
            MockRenderBackendConfig cfg{};
            cfg.autoCompleteOnSubmit = true;
            MockRenderBackend backend(cfg);

            auto ctxRes = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
            ASSERT_NE(ctx, nullptr);

            BackendBufferDesc srcDesc{};
            srcDesc.size   = 128u;
            srcDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
            srcDesc.memory = MemoryType::CPU_TO_GPU;

            BackendBufferDesc dstDesc{};
            dstDesc.size   = 128u;
            dstDesc.usage  = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
            dstDesc.memory = MemoryType::GPU_ONLY;

            BackendImageDesc imgDesc{};
            imgDesc.imageType   = ImageType::IMAGE_2D;
            imgDesc.format      = PixelFormat::RGBA8_UNORM;
            imgDesc.extent      = Extent3D{8u, 4u, 1u};
            imgDesc.mipLevels   = 1u;
            imgDesc.arrayLayers = 1u;
            imgDesc.samples     = SampleCount::X1;
            imgDesc.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
            imgDesc.memory      = MemoryType::GPU_ONLY;

            const auto srcRes = backend.CreateBuffer(srcDesc);
            const auto dstRes = backend.CreateBuffer(dstDesc);
            const auto imgRes = backend.CreateImage(imgDesc);
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(srcRes));
            ASSERT_TRUE(std::holds_alternative<BufferHandle>(dstRes));
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes));
            const auto src = std::get<BufferHandle>(srcRes);
            const auto dst = std::get<BufferHandle>(dstRes);
            const auto img = std::get<ImageHandle>(imgRes);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(dst, CopyBufferState::COMMON)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));

            const auto graph = MakeCopyAndClearGraph(1u, src, dst, 128u, img, imgDesc);

            // Direct AnalyzeFrameGraph increments invocation counter by strictly 1.
            const uint64_t beforeDirect = GetAnalyzeFrameGraphInvocationCount();
            const auto     directRes    = AnalyzeFrameGraph(*graph);
            const uint64_t afterDirect  = GetAnalyzeFrameGraphInvocationCount();
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(directRes));
            EXPECT_EQ(afterDirect - beforeDirect, 1u);

            // MockRenderBackend IFrameContext::Compile increments invocation counter by strictly 1.
            const auto slotRes = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            const auto slot = std::get<BackendFrameSlot>(slotRes);

            const uint64_t beforeCompile = GetAnalyzeFrameGraphInvocationCount();
            auto           compileRes    = ctx->Compile(slot, graph);
            const uint64_t afterCompile  = GetAnalyzeFrameGraphInvocationCount();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compileRes));
            EXPECT_EQ(afterCompile - beforeCompile, 1u);

            std::get<std::unique_ptr<BackendCompiledFrame>>(compileRes).reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
            ctx.reset();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(src)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(dst)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
            backend.WaitIdle();
            backend.ReclaimRetired();
        }

    } // namespace
} // namespace sky::aurora
