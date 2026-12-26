#include <gtest/gtest.h>

#include "FrameOrchestrator.h"
#include "graph/FrameGraphBuilder.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderParameters.h>
#include <common/MockRenderBackend.h>
#include <core/hash/Fnv1a.h>
#include <core/math/Matrix4.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora::blind_test {
    namespace {

        constexpr float kPi = 3.14159265358979323846f;

        Matrix4 MakeForwardPerspectiveZeroToOne(float fovyRadians, float aspect, float nearZ, float farZ)
        {
            const float invHalfTan = std::cos(0.5f * fovyRadians) / std::sin(0.5f * fovyRadians);
            Matrix4     ret;
            ret[0][0] = invHalfTan / aspect;
            ret[1][1] = invHalfTan;
            ret[2][2] = -farZ / (farZ - nearZ);
            ret[2][3] = -1.f;
            ret[3][2] = -(farZ * nearZ) / (farZ - nearZ);
            return ret;
        }

        Matrix4 MakeTranslation(float x, float y, float z)
        {
            Matrix4 m = RenderIdentityMatrix();
            m[3]      = Vector4{x, y, z, 1.f};
            return m;
        }

        MeshGeometryData MakeSimpleTriangleMesh(float scale)
        {
            const std::array<Vector3, 3>  pos = {Vector3{-scale, 0.f, 0.f}, Vector3{scale, 0.f, 0.f}, Vector3{0.f, scale, 0.f}};
            const std::array<uint32_t, 3> idx = {0u, 1u, 2u};
            MeshBuilder                   builder;
            builder.SetPositions(pos).SetIndices(idx).AddSubMesh(0u, 3u);
            auto res = builder.Build();
            EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(res));
            return std::get<MeshGeometryData>(std::move(res));
        }

        ShaderStageArtifactPtr MakeSealedMockStage(ShaderStageFlagBit stage, const char *entry, ShaderReflection refl)
        {
            static constexpr std::array<uint8_t, 20> kDummySpirv = {
                0x03u, 0x02u, 0x23u, 0x07u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
                0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            };
            ShaderStageArtifact art;
            art.data.assign(kDummySpirv.begin(), kDummySpirv.end());
            art.identity.sourcePath  = "blind-test/orch-material.slang";
            art.identity.sourceEntry = entry;
            art.identity.nativeEntry = entry;
            art.identity.stage       = stage;
            art.identity.sourceHash  = Fnv1a64("blind-test/orch-material.slang");
            art.identity.variantHash = Fnv1a64("");
            art.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
            art.identity.producer    = {"blind-test-orch", "1", 1u, ShaderReflection::kProtocolVersion, 0u};

            refl.kind         = ShaderReflectionKind::STAGE;
            refl.stages       = stage;
            refl.complete     = true;
            refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            refl.nativeBindings.clear();
            for (const auto &res : refl.resources) {
                refl.nativeBindings.push_back(ShaderNativeBinding{
                    .set      = res.set,
                    .binding  = res.binding,
                    .stage    = stage,
                    .index    = res.binding,
                    .category = ShaderNativeCategory::DESCRIPTOR,
                    .space    = res.set,
                    .count    = res.count,
                });
            }
            art.reflection = std::move(refl);
            std::string err;
            EXPECT_TRUE(SealShaderArtifact(art, err)) << err;
            return std::make_shared<const ShaderStageArtifact>(std::move(art));
        }

        std::shared_ptr<const RenderMaterialData> MakeSimpleMaterialData()
        {
            ShaderReflection vsRefl;
            vsRefl.vertexInputs = {ShaderVertexInput{"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u}};
            const auto vsArt    = MakeSealedMockStage(ShaderStageFlagBit::VS, "VSMain", vsRefl);

            ShaderReflection fsRefl;
            ShaderBlockLayout block;
            block.name       = "gOrchMaterial";
            block.structName = "OrchMaterialParams";
            block.set        = 2u;
            block.binding    = 0u;
            block.size       = 16u;
            block.alignment  = 16u;
            block.members    = {
                ShaderBlockMember{
                    .name        = "tint",
                    .offset      = 0u,
                    .size        = 16u,
                    .scalarType  = ShaderScalarType::FLOAT,
                    .kind        = ShaderTypeKind::VECTOR,
                    .rows        = 1u,
                    .cols        = 4u,
                    .alignment   = 16u,
                    .scalarBytes = 4u,
                },
            };
            fsRefl.blocks         = {block};
            fsRefl.declaredBlocks = {block};

            ShaderResource ubo;
            ubo.name             = "gOrchMaterial";
            ubo.type             = ShaderResourceType::UNIFORM_BUFFER;
            ubo.set              = 2u;
            ubo.binding          = 0u;
            ubo.count            = 1u;
            ubo.stages           = ShaderStageFlagBit::FS;
            ubo.declarationOwner = "blind-test/orch";
            fsRefl.resources     = {ubo};
            fsRefl.declarations  = {ubo};
            const auto fsArt     = MakeSealedMockStage(ShaderStageFlagBit::FS, "FSMain", fsRefl);

            RenderTechniqueData program;
            program.backend  = API::VULKAN;
            program.vertex   = vsArt;
            program.fragment = fsArt;
            program.depth    = RasterDepthState{.test = true, .write = true, .compare = CompareOp::LESS_OR_EQUAL};
            program.cullMode = CullModeFlagBits::BACK;

            std::string err;
            EXPECT_TRUE(MergeShaderReflections(vsArt->reflection, program.reflection, err)) << err;
            EXPECT_TRUE(MergeShaderReflections(fsArt->reflection, program.reflection, err)) << err;
            program.reflection.vertexInputs = vsRefl.vertexInputs;

            auto matData = std::make_shared<RenderMaterialData>();
            EXPECT_TRUE(BuildMaterialSchema(program.reflection, program.variantSchema, matData->schema, err)) << err;

            RenderMaterialTechnique tech;
            tech.tag            = Name("opaque");
            tech.program        = std::move(program);
            tech.parameters.set = 2u;
            tech.parameters.values.push_back(RenderMaterialValue{Name("tint"), MakeShaderData<Vector4>(Vector4{1.f, 1.f, 1.f, 1.f})});
            matData->techniques.push_back(std::move(tech));
            return matData;
        }

        std::shared_ptr<const FrozenFrameGraph> MakeClearImageGraph(ImageHandle img, const Image::Descriptor &desc, ClearValue clearColor)
        {
            FrameGraphBuilder builder;
            FrameGraphImage   fgImg;
            fgImg.image       = img;
            fgImg.descriptor  = desc;
            fgImg.initial     = ImageLayout::UNDEFINED;
            fgImg.final       = ImageLayout::SHADER_READ_ONLY;
            fgImg.initialized = false;
            const auto hRes   = builder.Import(fgImg);
            EXPECT_TRUE(std::holds_alternative<GraphImageHandle>(hRes));
            const auto h = std::get<GraphImageHandle>(hRes);

            ClearImagePass clear;
            clear.image      = h;
            clear.color      = clearColor;
            clear.sideEffect = true;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.ClearImage(clear)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(h)));

            auto frozen = builder.Freeze();
            EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
            return std::get<std::shared_ptr<const FrozenFrameGraph>>(std::move(frozen));
        }

        std::optional<SubmissionAccepted>
        CompileEncodeAndSubmit(IFrameContext &ctx, BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph)
        {
            auto compiled = ctx.Compile(slot, std::move(graph));
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled)) {
                return std::nullopt;
            }
            auto disp = ctx.Dispatch(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            if (!std::holds_alternative<EncodingTicket>(disp)) {
                return std::nullopt;
            }
            FrameCollectResult col = FramePending{};
            for (int i = 0; i < 400; ++i) {
                col = ctx.TryCollect(std::get<EncodingTicket>(disp));
                if (!std::holds_alternative<FramePending>(col)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(col)) {
                return std::nullopt;
            }
            auto sub = ctx.Submit(std::get<std::unique_ptr<RecordedFrame>>(col));
            if (const auto *accepted = std::get_if<SubmissionAccepted>(&sub)) {
                return *accepted;
            }
            return std::nullopt;
        }

        enum class InjectedFailurePoint : uint8_t {
            NONE = 0,
            BEGIN_SLOT,
            COMPILE,
            COLLECT_ENCODE_FAILED,
            SUBMIT_REJECTED,
            END,
        };

        struct ContextErrorInjection {
            InjectedFailurePoint point         = InjectedFailurePoint::NONE;
            uint32_t             triggerAtCall = 1u;
            FrameError           error;
        };

        // Instrumented IFrameContext decorator for zero-polling checks, fault injection, and graph capture.
        class InstrumentedFrameContext final : public IFrameContext {
        public:
            struct HoldState {
                mutable std::mutex      mutex;
                std::condition_variable cv;
                uint32_t                holdDispatchOrdinal = 0u;
                uint64_t                heldSessionId       = 0u;
                bool                    heldReached         = false;
                bool                    heldReleased        = false;

                void Release()
                {
                    {
                        std::lock_guard lock(mutex);
                        heldReleased        = true;
                        holdDispatchOrdinal = 0u;
                    }
                    cv.notify_all();
                }
            };

            explicit InstrumentedFrameContext(std::unique_ptr<IFrameContext> innerCtx) : inner(std::move(innerCtx)) {}

            std::shared_ptr<HoldState> GetHoldState() const noexcept { return holdState; }

            void SetErrorInjection(ContextErrorInjection inj)
            {
                std::lock_guard lock(mutex);
                injection          = std::move(inj);
                injectionCallCount = 0u;
            }

            void HoldNextDispatch(uint32_t ordinal)
            {
                std::lock_guard lock(holdState->mutex);
                holdState->holdDispatchOrdinal = ordinal;
                holdState->heldReleased        = false;
                holdState->heldReached         = false;
            }

            bool WaitUntilHeld(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
            {
                std::unique_lock lock(holdState->mutex);
                return holdState->cv.wait_for(lock, timeout, [&]() { return holdState->heldReached; });
            }

            void ReleaseHeld() { holdState->Release(); }

            void SetRetainFirstCompiledGraph(bool retain)
            {
                std::lock_guard lock(mutex);
                retainFirstGraph = retain;
            }

            std::shared_ptr<const FrozenFrameGraph> GetRetainedFirstGraph() const
            {
                std::lock_guard lock(mutex);
                return retainedFirstGraph;
            }

            void ClearRetainedFirstGraph()
            {
                std::lock_guard lock(mutex);
                retainedFirstGraph.reset();
            }

            std::vector<const FrozenFrameGraph *> TakeObservedGraphPointers()
            {
                std::lock_guard lock(mutex);
                auto            out = std::move(observedGraphPtrs);
                observedGraphPtrs.clear();
                return out;
            }

            uint64_t PollCompletedCalls() const noexcept { return pollCompletedCalls.load(std::memory_order_acquire); }
            uint64_t SubmitCalls() const noexcept { return submitCalls.load(std::memory_order_acquire); }
            uint64_t LastSubmittedSerial() const noexcept { return lastSubmittedSerial.load(std::memory_order_acquire); }
            uint64_t LastExpectedValue() const noexcept { return lastExpectedValue.load(std::memory_order_acquire); }
            uint32_t DispatchCount() const noexcept { return dispatchCount.load(std::memory_order_acquire); }
            bool     HasCompletionNotifyInstalled() const noexcept { return notifyInstalled.load(std::memory_order_acquire); }
            uint64_t CompletionNotifyFireCount() const noexcept { return notifyFireCount.load(std::memory_order_acquire); }

            bool WaitUntilSubmitCount(uint64_t expected, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
            {
                std::unique_lock lock(mutex);
                return cv.wait_for(lock, timeout, [&]() { return submitCalls.load(std::memory_order_acquire) >= expected; });
            }

            BeginBackendSlotResult BeginSlot() noexcept override
            {
                if (auto err = ConsumeInjection(InjectedFailurePoint::BEGIN_SLOT)) {
                    return *err;
                }
                auto res = inner->BeginSlot();
                if (const auto *slot = std::get_if<BackendFrameSlot>(&res)) {
                    lastExpectedValue.store(inner->ExpectedValue(*slot), std::memory_order_release);
                }
                return res;
            }

            std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept override
            {
                return inner->AllocateFrameUpload(slot, size, alignment);
            }

            FrameCompileResult Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override
            {
                {
                    std::lock_guard lock(mutex);
                    observedGraphPtrs.push_back(graph.get());
                    if (retainFirstGraph && !retainedFirstGraph && graph) {
                        retainedFirstGraph = graph;
                    }
                }
                if (auto err = ConsumeInjection(InjectedFailurePoint::COMPILE)) {
                    return *err;
                }
                return inner->Compile(slot, std::move(graph));
            }

            FrameDispatchResult Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool) noexcept override
            {
                auto res = inner->Dispatch(compiled, workerPool);
                if (const auto *ticket = std::get_if<EncodingTicket>(&res)) {
                    const uint32_t ordinal = dispatchCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    std::lock_guard lock(holdState->mutex);
                    if (holdState->holdDispatchOrdinal != 0u && ordinal == holdState->holdDispatchOrdinal) {
                        holdState->heldSessionId = ticket->sessionId;
                        holdState->heldReached   = true;
                        holdState->cv.notify_all();
                    }
                }
                return res;
            }

            FrameCollectResult TryCollect(const EncodingTicket &ticket) noexcept override
            {
                {
                    std::lock_guard lock(holdState->mutex);
                    if (holdState->heldSessionId != 0u && ticket.sessionId == holdState->heldSessionId && !holdState->heldReleased) {
                        return FramePending{};
                    }
                }
                if (auto err = ConsumeInjection(InjectedFailurePoint::COLLECT_ENCODE_FAILED)) {
                    (void)inner->Cancel(ticket);
                    return EncodingFailed{*err};
                }
                return inner->TryCollect(ticket);
            }

            FrameOperationResult Cancel(const EncodingTicket &ticket) noexcept override { return inner->Cancel(ticket); }

            FrameSubmitResult Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                     std::span<const SurfacePresentItem> presents,
                                     std::span<const ReadbackRequest>    readbacks) noexcept override
            {
                if (auto err = ConsumeInjection(InjectedFailurePoint::SUBMIT_REJECTED)) {
                    return SubmissionRejected{*err};
                }
                auto res = inner->Submit(recorded, presents, readbacks);
                if (const auto *accepted = std::get_if<SubmissionAccepted>(&res)) {
                    lastSubmittedSerial.store(accepted->token.serial, std::memory_order_release);
                    submitCalls.fetch_add(1u, std::memory_order_acq_rel);
                    cv.notify_all();
                }
                return res;
            }

            FrameOperationResult Discard(BackendFrameSlot slot) noexcept override { return inner->Discard(slot); }

            size_t PollCompleted(std::span<FrameCompletion> destination) noexcept override
            {
                pollCompletedCalls.fetch_add(1u, std::memory_order_relaxed);
                return inner->PollCompleted(destination);
            }

            std::vector<CompletedReadback> ConsumeReadbacks() noexcept override { return inner->ConsumeReadbacks(); }
            TimelineId                     GetTimelineId() const noexcept override { return inner->GetTimelineId(); }
            uint64_t                       ExpectedValue(BackendFrameSlot slot) const noexcept override { return inner->ExpectedValue(slot); }
            uint64_t                       CompletedValue() const noexcept override { return inner->CompletedValue(); }

            FrameOperationResult TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override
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

            void SetCompletionNotify(std::function<void()> callback) override
            {
                notifyInstalled.store(static_cast<bool>(callback), std::memory_order_release);
                if (!callback) {
                    inner->SetCompletionNotify({});
                    return;
                }
                inner->SetCompletionNotify([this, cb = std::move(callback)]() {
                    notifyFireCount.fetch_add(1u, std::memory_order_relaxed);
                    cb();
                });
            }

            bool SetGpuProfilingEnabled(bool enabled) noexcept override { return inner->SetGpuProfilingEnabled(enabled); }
            bool IsGpuProfilingEnabled() const noexcept override { return inner->IsGpuProfilingEnabled(); }
            void WaitIdle() noexcept override { inner->WaitIdle(); }

        private:
            std::optional<FrameError> ConsumeInjection(InjectedFailurePoint target)
            {
                std::lock_guard lock(mutex);
                if (injection.point != target) {
                    return std::nullopt;
                }
                ++injectionCallCount;
                if (injectionCallCount == injection.triggerAtCall) {
                    const FrameError err = injection.error;
                    injection.point      = InjectedFailurePoint::NONE;
                    return err;
                }
                return std::nullopt;
            }

            std::unique_ptr<IFrameContext>          inner;
            std::shared_ptr<HoldState>              holdState = std::make_shared<HoldState>();
            mutable std::mutex                      mutex;
            std::condition_variable                 cv;
            ContextErrorInjection                   injection;
            uint32_t                                injectionCallCount = 0u;
            bool                                    retainFirstGraph   = false;
            std::shared_ptr<const FrozenFrameGraph> retainedFirstGraph;
            std::vector<const FrozenFrameGraph *>   observedGraphPtrs;
            std::atomic<uint64_t>                   pollCompletedCalls{0};
            std::atomic<uint64_t>                   submitCalls{0};
            std::atomic<uint64_t>                   lastSubmittedSerial{0};
            std::atomic<uint64_t>                   lastExpectedValue{0};
            std::atomic<uint32_t>                   dispatchCount{0};
            std::atomic<bool>                       notifyInstalled{false};
            std::atomic<uint64_t>                   notifyFireCount{0};
        };

        // Ensures a held encode dispatch is released even on early ASSERT failure or after context destruction.
        struct ScopedReleaseHeld final {
            std::shared_ptr<InstrumentedFrameContext::HoldState> hold;

            explicit ScopedReleaseHeld(InstrumentedFrameContext *ctx) : hold(ctx ? ctx->GetHoldState() : nullptr) {}

            ~ScopedReleaseHeld()
            {
                if (hold) {
                    hold->Release();
                }
            }
        };

        class InstrumentedBackend final : public IRenderBackend {
        public:
            explicit InstrumentedBackend(MockRenderBackendConfig cfg = {}) : inner(std::move(cfg)) {}

            MockRenderBackend &Mock() noexcept { return inner; }
            const MockRenderBackend &Mock() const noexcept { return inner; }

            InstrumentedFrameContext *LastContext() const noexcept
            {
                std::lock_guard lock(mutex);
                return lastContext;
            }

            void SetNextContextInjection(ContextErrorInjection inj)
            {
                std::lock_guard lock(mutex);
                pendingInjection = std::move(inj);
            }

            void SetDeferUploads(bool defer)
            {
                std::lock_guard lock(mutex);
                deferUploads = defer;
            }

            void ReleaseDeferredUploadsAndNotify()
            {
                std::vector<std::function<void()>> listeners;
                {
                    std::lock_guard lock(mutex);
                    deferUploads = false;
                    deferredUploadValues.clear();
                    listeners.reserve(uploadListeners.size());
                    for (const auto &[id, fn] : uploadListeners) {
                        if (fn) {
                            listeners.push_back(fn);
                        }
                    }
                }
                for (const auto &fn : listeners) {
                    fn();
                }
            }

            bool     HasUploadNotifyInstalled() const noexcept { return uploadNotifyInstalled.load(std::memory_order_acquire); }
            uint32_t CreatedContextsCount() const noexcept { return createdContexts.load(std::memory_order_acquire); }

            API                        GetAPI() const noexcept override { return inner.GetAPI(); }
            const AdapterInfo         &GetAdapterInfo() const noexcept override { return inner.GetAdapterInfo(); }
            const BackendCapabilities &GetCapabilities() const noexcept override { return inner.GetCapabilities(); }
            PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept override
            {
                return inner.GetFormatFeatureFlags(format);
            }

            std::variant<FrameError, BufferHandle> CreateBuffer(const BackendBufferDesc &desc) noexcept override
            {
                return inner.CreateBuffer(desc);
            }
            FrameOperationResult DestroyBuffer(BufferHandle handle) noexcept override { return inner.DestroyBuffer(handle); }
            FrameOperationResult WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept override
            {
                return inner.WriteHostBuffer(handle, offset, data);
            }

            std::variant<FrameError, ImageHandle>   CreateImage(const BackendImageDesc &desc) noexcept override { return inner.CreateImage(desc); }
            FrameOperationResult                    DestroyImage(ImageHandle handle) noexcept override { return inner.DestroyImage(handle); }
            std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept override
            {
                return inner.CreateSampler(desc);
            }
            FrameOperationResult                   DestroySampler(SamplerHandle handle) noexcept override { return inner.DestroySampler(handle); }
            std::variant<FrameError, ShaderHandle> CreateShader(const BackendShaderDesc &desc) noexcept override { return inner.CreateShader(desc); }
            FrameOperationResult                   DestroyShader(ShaderHandle handle) noexcept override { return inner.DestroyShader(handle); }

            std::optional<BackendBufferDesc>            GetBufferDesc(BufferHandle handle) const noexcept override { return inner.GetBufferDesc(handle); }
            std::optional<BackendImageDesc>             GetImageDesc(ImageHandle handle) const noexcept override { return inner.GetImageDesc(handle); }
            std::optional<BackendSamplerDesc>           GetSamplerDesc(SamplerHandle handle) const noexcept override { return inner.GetSamplerDesc(handle); }
            std::shared_ptr<const ShaderReflection>     GetShaderReflection(ShaderHandle handle) const noexcept override
            {
                return inner.GetShaderReflection(handle);
            }
            std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
            {
                return inner.GetShaderParameterTable(handle);
            }

            std::variant<FrameError, SurfaceHandle> CreateSurface(const BackendSurfaceDesc &desc) noexcept override { return inner.CreateSurface(desc); }
            SurfaceQueryResult                      QuerySurface(SurfaceHandle handle) const noexcept override { return inner.QuerySurface(handle); }
            SurfaceAcquireResult                    AcquireSurface(SurfaceHandle handle, uint64_t timeoutNs) noexcept override
            {
                return inner.AcquireSurface(handle, timeoutNs);
            }
            FrameOperationResult AbandonSurface(SurfaceHandle handle, uint64_t acquireSerial) noexcept override
            {
                return inner.AbandonSurface(handle, acquireSerial);
            }
            FrameOperationResult ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept override
            {
                return inner.ResizeSurface(handle, width, height);
            }
            FrameOperationResult DestroySurface(SurfaceHandle handle) noexcept override { return inner.DestroySurface(handle); }

            std::variant<FrameError, BindlessHandle> RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept override
            {
                return inner.RegisterBindlessImage(image, kind);
            }
            std::variant<FrameError, BindlessHandle>
            RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range) noexcept override
            {
                return inner.RegisterBindlessBuffer(buffer, kind, offset, range);
            }
            std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(SamplerHandle sampler) noexcept override
            {
                return inner.RegisterBindlessSampler(sampler);
            }
            FrameOperationResult UnregisterBindless(BindlessHandle handle) noexcept override { return inner.UnregisterBindless(handle); }

            std::variant<FrameError, std::unique_ptr<IFrameContext>> CreateFrameContext(const FrameContextInit &init) noexcept override
            {
                auto res = inner.CreateFrameContext(init);
                if (auto *err = std::get_if<FrameError>(&res)) {
                    return *err;
                }
                auto  wrapped = std::make_unique<InstrumentedFrameContext>(std::move(std::get<std::unique_ptr<IFrameContext>>(res)));
                auto *raw     = wrapped.get();
                createdContexts.fetch_add(1u, std::memory_order_relaxed);
                {
                    std::lock_guard lock(mutex);
                    if (pendingInjection.point != InjectedFailurePoint::NONE) {
                        raw->SetErrorInjection(pendingInjection);
                        pendingInjection.point = InjectedFailurePoint::NONE;
                    }
                    lastContext = raw;
                }
                return std::unique_ptr<IFrameContext>(std::move(wrapped));
            }

            std::variant<FrameError, UploadStaging> AcquireUploadStaging(uint64_t size, uint64_t alignment) noexcept override
            {
                return inner.AcquireUploadStaging(size, alignment);
            }
            FrameOperationResult ReleaseUploadStaging(uint64_t stagingToken) noexcept override { return inner.ReleaseUploadStaging(stagingToken); }

            std::variant<FrameError, SyncPoint> SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue) noexcept override
            {
                auto res = inner.SubmitUploads(commands, preferredQueue);
                if (const auto *sp = std::get_if<SyncPoint>(&res)) {
                    std::lock_guard lock(mutex);
                    if (deferUploads) {
                        deferredUploadValues.insert(sp->value);
                    }
                }
                return res;
            }

            UploadStatus QueryUpload(SyncPoint point) const noexcept override
            {
                {
                    std::lock_guard lock(mutex);
                    if (deferredUploadValues.contains(point.value)) {
                        return UploadStatus::PENDING;
                    }
                }
                return inner.QueryUpload(point);
            }

            TimelineId GetUploadTimelineId() const noexcept override { return inner.GetUploadTimelineId(); }

            uint64_t AddUploadCompletionListener(std::function<void()> callback) override
            {
                const uint64_t id = inner.AddUploadCompletionListener(callback);
                if (id != 0u) {
                    std::lock_guard lock(mutex);
                    uploadListeners[id] = std::move(callback);
                    uploadNotifyInstalled.store(true, std::memory_order_release);
                }
                return id;
            }

            void RemoveUploadCompletionListener(uint64_t listenerId) noexcept override
            {
                inner.RemoveUploadCompletionListener(listenerId);
                std::lock_guard lock(mutex);
                uploadListeners.erase(listenerId);
                uploadNotifyInstalled.store(!uploadListeners.empty(), std::memory_order_release);
            }

            RetireSet CaptureRetireSet() const noexcept override { return inner.CaptureRetireSet(); }
            bool      IsRetired(const RetireSet &retireSet) const noexcept override { return inner.IsRetired(retireSet); }
            bool      IsPointCompleted(SyncPoint point) const noexcept override { return inner.IsPointCompleted(point); }
            void      EnqueueRetire(RetireSet retireSet, std::function<void()> releaser) override
            {
                inner.EnqueueRetire(std::move(retireSet), std::move(releaser));
            }
            size_t ReclaimRetired() noexcept override { return inner.ReclaimRetired(); }

            bool SetTransientAliasingMode(TransientAliasingMode mode) noexcept override { return inner.SetTransientAliasingMode(mode); }
            TransientAliasingMode GetTransientAliasingMode() const noexcept override { return inner.GetTransientAliasingMode(); }
            void WaitIdle() noexcept override { inner.WaitIdle(); }

        private:
            MockRenderBackend         inner;
            mutable std::mutex        mutex;
            InstrumentedFrameContext *lastContext = nullptr;
            ContextErrorInjection     pendingInjection;
            bool                      deferUploads = false;
            std::set<uint64_t>                        deferredUploadValues;
            std::map<uint64_t, std::function<void()>> uploadListeners;
            std::atomic<bool>                         uploadNotifyInstalled{false};
            std::atomic<uint32_t>                     createdContexts{0};
        };

        class VaryingClearFeature final : public IFrameGraphFeature {
        public:
            explicit VaryingClearFeature(ViewportId targetVp, std::string nameStr = "blind.varying.clear")
                : viewport(targetVp), featureName(std::move(nameStr))
            {
            }

            Name GetName() const override { return Name(featureName.c_str()); }

            FrameOperationResult BuildView(FrameGraphBuildContext &context, const PreparedViewData &view) override
            {
                std::lock_guard lock(mutex);
                observedDrawCounts.push_back(view.preparedDraws.size());
                if (context.GetInputs().prepared) {
                    observedPreparedRefs.push_back(context.GetInputs().prepared);
                }
                return FrameOperationComplete{};
            }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &) override
            {
                const uint64_t seq = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;
                const auto     out = context.GetOutput(viewport);
                if (!out) {
                    return FrameOperationComplete{};
                }
                // Vary clear color and transient pass count per frame to detect any FrozenFrameGraph clobbering.
                const uint32_t extraTransients = static_cast<uint32_t>(seq % 3u);
                for (uint32_t i = 0; i < extraTransients; ++i) {
                    Image::Descriptor td;
                    td.format = PixelFormat::RGBA8_UNORM;
                    td.extent = Extent3D{8u, 8u, 1u};
                    td.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
                    auto tRes = context.CreateImage(td);
                    if (const auto *th = std::get_if<GraphImageHandle>(&tRes)) {
                        ClearImagePass tc;
                        tc.image        = *th;
                        tc.color        = ClearValue(static_cast<float>(seq), static_cast<float>(i), 0.f, 1.f);
                        tc.sideEffect   = true;
                        tc.profileLabel = "extra_transient_" + std::to_string(seq) + "_" + std::to_string(i);
                        (void)context.ClearImage(std::move(tc));
                    }
                }

                ClearImagePass clear;
                clear.image        = out->color;
                clear.color        = ClearValue(static_cast<float>(seq) * 0.1f, 0.25f, 0.5f, 1.0f);
                clear.sideEffect   = true;
                clear.profileLabel = "frame_clear_" + std::to_string(seq);
                if (const auto res = context.ClearImage(std::move(clear)); std::holds_alternative<FrameError>(res)) {
                    return res;
                }
                return context.Export(out->color);
            }

            std::vector<size_t> GetObservedDrawCounts() const
            {
                std::lock_guard lock(mutex);
                return observedDrawCounts;
            }

            std::vector<std::shared_ptr<const PreparedFrame>> GetObservedPreparedRefs() const
            {
                std::lock_guard lock(mutex);
                return observedPreparedRefs;
            }

        private:
            ViewportId                                        viewport;
            std::string                                       featureName;
            mutable std::mutex                                mutex;
            std::vector<size_t>                               observedDrawCounts;
            std::vector<std::shared_ptr<const PreparedFrame>> observedPreparedRefs;
        };

        FrameExtensionPayload MakeFeaturePayload(Name feature, std::initializer_list<ViewportId> outputs)
        {
            FrameExtensionPayload payload;
            payload.feature = feature;
            payload.outputs.assign(outputs.begin(), outputs.end());
            return payload;
        }

        PacketSubmitResult SubmitWithBusyRetry(FrameOrchestrator              &orchestrator,
                                               std::unique_ptr<FramePacket>   &packet,
                                               std::vector<RendererEvent>     *drainedEvents = nullptr,
                                               std::chrono::milliseconds       timeout       = std::chrono::milliseconds(4000))
        {
            const auto                    deadline = std::chrono::steady_clock::now() + timeout;
            std::array<RendererEvent, 32> batch;
            while (true) {
                const auto res = orchestrator.TrySubmit(packet);
                if (res.status != PacketSubmitStatus::BUSY || std::chrono::steady_clock::now() >= deadline) {
                    return res;
                }
                const size_t n = orchestrator.PollEvents(batch);
                if (drainedEvents != nullptr) {
                    for (size_t i = 0; i < n; ++i) {
                        drainedEvents->push_back(std::move(batch[i]));
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        std::vector<RendererEvent> DrainUntilEvent(FrameOrchestrator                                   &orchestrator,
                                                   InstrumentedBackend                                 *backendToAutoComplete,
                                                   const std::function<bool(const RendererEvent &)>    &predicate,
                                                   std::chrono::milliseconds                            timeout = std::chrono::milliseconds(4000))
        {
            std::vector<RendererEvent>    collected;
            std::array<RendererEvent, 32> batch;
            const auto                    deadline = std::chrono::steady_clock::now() + timeout;
            while (std::chrono::steady_clock::now() < deadline) {
                if (backendToAutoComplete != nullptr) {
                    if (auto *ctx = backendToAutoComplete->LastContext()) {
                        const uint64_t submitted = ctx->LastSubmittedSerial();
                        if (submitted > 0u) {
                            backendToAutoComplete->Mock().CompleteUpTo(submitted);
                        }
                    }
                }
                const size_t n = orchestrator.PollEvents(batch);
                for (size_t i = 0; i < n; ++i) {
                    const bool matched = predicate(batch[i]);
                    collected.push_back(std::move(batch[i]));
                    if (matched) {
                        return collected;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return collected;
        }

    } // namespace

    // -------------------------------------------------------------------------
    // 1. Direct ready-to-use IFrameContext lifecycle
    // -------------------------------------------------------------------------

    TEST(FrameContextLifecycle, ReadyToUseOnCreationTracksStateAndCleansUpOnDestruction)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = false;
        MockRenderBackend backend(cfg);

        auto ctxRes = backend.CreateFrameContext();
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
        auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));

        // Freshly created context is immediately active without Attach/Detach ceremony.
        BackendBufferDesc bDesc{.size = 128u, .usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST};
        BackendImageDesc  iDesc{
             .format = PixelFormat::RGBA8_UNORM,
             .extent = Extent3D{8u, 8u, 1u},
             .usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED,
        };
        const BufferHandle buf = std::get<BufferHandle>(backend.CreateBuffer(bDesc));
        const ImageHandle  img = std::get<ImageHandle>(backend.CreateImage(iDesc));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackBuffer(buf, CopyBufferState::COMMON)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TrackImage(img, ImageBoundaryState{ImageLayout::UNDEFINED})));
        EXPECT_TRUE(std::holds_alternative<TrackedBufferStateSnapshot>(ctx->GetBufferState(buf)));
        EXPECT_TRUE(std::holds_alternative<TrackedImageStateSnapshot>(ctx->GetImageState(img)));

        const auto slotRes = ctx->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        const BackendFrameSlot slot = std::get<BackendFrameSlot>(slotRes);

        Image::Descriptor fgDesc{.format = iDesc.format, .extent = iDesc.extent, .usage = iDesc.usage};
        auto              compiled = ctx->Compile(slot, MakeClearImageGraph(img, fgDesc, ClearValue(1.f, 0.f, 0.f, 1.f)));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispRes = ctx->Dispatch(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
        const EncodingTicket ticket = std::get<EncodingTicket>(dispRes);

        // Cancelling ticket & discarding slot advances completed timeline cleanly.
        const uint64_t expectedValue = ctx->ExpectedValue(slot);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Cancel(ticket)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
        EXPECT_EQ(ctx->CompletedValue(), expectedValue);

        // Submitting a real frame and letting ~IFrameContext drain via WaitIdle leaves zero leaked resources.
        const auto slot2 = std::get<BackendFrameSlot>(ctx->BeginSlot());
        const auto sub2  = CompileEncodeAndSubmit(*ctx, slot2, MakeClearImageGraph(img, fgDesc, ClearValue(0.f, 1.f, 0.f, 1.f)));
        ASSERT_TRUE(sub2.has_value());
        backend.CompleteUpTo(sub2->token.serial);
        std::array<FrameCompletion, 8> completions{};
        ASSERT_EQ(ctx->PollCompleted(completions), 1u);
        EXPECT_EQ(completions[0].token.serial, sub2->token.serial);
        EXPECT_EQ(completions[0].status, FrameCompletionStatus::COMPLETE);

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackBuffer(buf)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->UntrackImage(img)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetBufferState(buf)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(ctx->GetImageState(img)));

        ctx.reset();
        EXPECT_EQ(backend.GetActiveFrameContextCount(), 0u);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(buf)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img)));
        backend.ReclaimRetired();
        EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
        EXPECT_EQ(backend.GetLiveResourceCounts().images, 0u);
    }

    TEST(FrameContextLifecycle, MaxFrameContextsLimitAndRecycle)
    {
        MockRenderBackend backend;
        std::vector<std::unique_ptr<IFrameContext>> contexts;

        // Default maxFrameContexts is 4; exceeding must return FrameErrorCode::OUT_OF_MEMORY.
        for (uint32_t i = 0; i < 4u; ++i) {
            auto res = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(res)) << "Context index " << i;
            contexts.push_back(std::move(std::get<std::unique_ptr<IFrameContext>>(res)));
        }

        const auto overflow = backend.CreateFrameContext();
        ASSERT_TRUE(std::holds_alternative<FrameError>(overflow));
        EXPECT_EQ(std::get<FrameError>(overflow).code, FrameErrorCode::OUT_OF_MEMORY);

        // Destroying one context recycles its slot cleanly.
        contexts.pop_back();
        auto recycled = backend.CreateFrameContext();
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(recycled));
        contexts.push_back(std::move(std::get<std::unique_ptr<IFrameContext>>(recycled)));

        contexts.clear();
        backend.WaitIdle();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.GetLiveResourceCounts().buffers, 0u);
    }

    TEST(FrameContextLifecycle, OrchestratorRestartCyclesLeakZeroHandles)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        for (uint32_t restart = 0; restart < 4u; ++restart) {
            FrameOrchestratorInit init;
            init.maxPendingPackets = 4u;
            auto orchRes           = FrameOrchestrator::Create(backend, init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
            auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

            const ViewportId      vp{0u, restart + 1u};
            const RenderFeatureId featId{0u, restart + 1u};
            auto                  feature = std::make_shared<VaryingClearFeature>(vp);

            std::vector<RendererEvent> events;
            for (uint64_t seq = 1u; seq <= 3u; ++seq) {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = seq;
                if (seq == 1u) {
                    pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
                    pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
                }
                pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
                ASSERT_EQ(SubmitWithBusyRetry(*orchestrator, pkt, &events).status, PacketSubmitStatus::ACCEPTED);
            }

            bool sawFinal = false;
            for (const auto &ev : events) {
                if (const auto *done = std::get_if<FrameCompleted>(&ev); done && done->sequence == 3u) {
                    sawFinal = true;
                }
            }
            if (!sawFinal) {
                auto tail = DrainUntilEvent(*orchestrator, &backend, [](const RendererEvent &ev) {
                    const auto *done = std::get_if<FrameCompleted>(&ev);
                    return done != nullptr && done->sequence == 3u;
                });
                for (auto &ev : tail) {
                    events.push_back(std::move(ev));
                }
            }
            uint32_t completedCount = 0u;
            for (const auto &ev : events) {
                if (const auto *done = std::get_if<FrameCompleted>(&ev)) {
                    EXPECT_LE(done->sequence, 3u);
                    ++completedCount;
                }
            }
            EXPECT_EQ(completedCount, 3u);

            orchestrator->RequestShutdown();
            orchestrator->Join();
            orchestrator.reset();
            backend.ReclaimRetired();

            EXPECT_EQ(backend.CreatedContextsCount(), restart + 1u);
            EXPECT_EQ(backend.Mock().GetActiveFrameContextCount(), 0u);
            const auto live = backend.Mock().GetLiveResourceCounts();
            EXPECT_EQ(live.buffers, 0u);
            EXPECT_EQ(live.images, 0u);
            EXPECT_EQ(live.shaders, 0u);
            EXPECT_EQ(live.samplers, 0u);
        }
    }

    // -------------------------------------------------------------------------
    // 2. Idle wakeup & zero 1ms polling (N7)
    // -------------------------------------------------------------------------

    TEST(IdleWakeupAndZeroPolling, IdleRendererEmitsZeroPeriodicWakeups)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

        (void)DrainUntilEvent(*orchestrator, &backend, [](const RendererEvent &ev) {
            const auto *done = std::get_if<FrameCompleted>(&ev);
            return done != nullptr && done->sequence == 1u;
        });

        // Allow coordinator to settle completely into idle sleep.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        const uint64_t wakesBefore = orchestrator->GetTelemetry().wakeCount;
        const uint64_t pollsBefore = backend.LastContext()->PollCompletedCalls();

        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        const uint64_t wakesAfter = orchestrator->GetTelemetry().wakeCount;
        const uint64_t pollsAfter = backend.LastContext()->PollCompletedCalls();

        EXPECT_EQ(wakesAfter, wakesBefore);
        EXPECT_EQ(pollsAfter, pollsBefore);

        orchestrator->RequestShutdown();
        orchestrator->Join();
    }

    TEST(IdleWakeupAndZeroPolling, InFlightGpuFrameSleepsWithout1MsPollingUntilCompletionNotifyFires)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = false;
        InstrumentedBackend backend(cfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        auto *ctx = backend.LastContext();
        ASSERT_NE(ctx, nullptr);
        EXPECT_TRUE(ctx->HasCompletionNotifyInstalled());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

        ASSERT_TRUE(ctx->WaitUntilSubmitCount(1u));
        const uint64_t serial = ctx->LastSubmittedSerial();
        ASSERT_GT(serial, 0u);

        // Give coordinator 20ms to finish post-submit bookkeeping and enter sleep.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        const uint64_t wakesStart = orchestrator->GetTelemetry().wakeCount;
        const uint64_t pollsStart = ctx->PollCompletedCalls();

        // Keep GPU frame in flight for 120ms: a 1ms loop would fire ~60-120 times; native notify sleeps cleanly.
        std::this_thread::sleep_for(std::chrono::milliseconds(120));

        const uint64_t wakesDelta = orchestrator->GetTelemetry().wakeCount - wakesStart;
        const uint64_t pollsDelta = ctx->PollCompletedCalls() - pollsStart;
        EXPECT_LE(wakesDelta, 3u);
        EXPECT_LE(pollsDelta, 3u);

        // Frame must NOT have spuriously completed yet.
        std::array<RendererEvent, 16> earlyEvents;
        const size_t                  earlyCount = orchestrator->PollEvents(earlyEvents);
        for (size_t i = 0; i < earlyCount; ++i) {
            EXPECT_FALSE(std::holds_alternative<FrameCompleted>(earlyEvents[i]));
        }

        // Complete GPU frame on MockRenderBackend -> native SetCompletionNotify wakes coordinator promptly.
        const auto tComplete = std::chrono::steady_clock::now();
        backend.Mock().CompleteUpTo(serial);

        const auto events = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
            const auto *done = std::get_if<FrameCompleted>(&ev);
            return done != nullptr && done->sequence == 1u;
        }, std::chrono::milliseconds(1000));
        const auto wakeLatencyMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tComplete).count();

        bool sawCompleted = false;
        for (const auto &ev : events) {
            if (const auto *done = std::get_if<FrameCompleted>(&ev); done && done->sequence == 1u) {
                sawCompleted = true;
            }
        }
        EXPECT_TRUE(sawCompleted);
        EXPECT_GT(ctx->CompletionNotifyFireCount(), 0u);
        EXPECT_LT(wakeLatencyMs, 250);

        orchestrator->RequestShutdown();
        orchestrator->Join();
    }

    TEST(IdleWakeupAndZeroPolling, UploadCompletionNotifyInstalledAndWakesWithoutBusyPolling)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        EXPECT_TRUE(backend.HasUploadNotifyInstalled());

        auto host = orchestrator->GetResourceHost();
        backend.SetDeferUploads(true);
        auto mesh = host->CreateMesh(MakeSimpleTriangleMesh(1.f), Uuid::Create(), 1u);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
        (void)DrainUntilEvent(*orchestrator, &backend, [](const RendererEvent &ev) {
            const auto *done = std::get_if<FrameCompleted>(&ev);
            return done != nullptr && done->sequence == 1u;
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const uint64_t wakesStart = orchestrator->GetTelemetry().wakeCount;
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        EXPECT_LE(orchestrator->GetTelemetry().wakeCount - wakesStart, 3u);

        backend.ReleaseDeferredUploadsAndNotify();
        mesh = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
    }

    // -------------------------------------------------------------------------
    // 3. Unified IsDeviceLostError() (P1-13)
    // -------------------------------------------------------------------------

    TEST(UnifiedDeviceLost, SubmitRejectedWithDeviceLostCauseTransitionsToFailed)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        backend.SetNextContextInjection(ContextErrorInjection{
            .point         = InjectedFailurePoint::SUBMIT_REJECTED,
            .triggerAtCall = 1u,
            .error         = FrameError{FrameErrorCode::SUBMIT_REJECTED, "vkQueueSubmit lost", GpuError{GpuErrorCode::DEVICE_LOST, -4}},
        });

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

        const auto failEvents = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
            return std::holds_alternative<RendererFailure>(ev);
        });

        bool sawDeviceLostFailure = false;
        for (const auto &ev : failEvents) {
            if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                if (fail->packetSequence == 1u && fail->error.code == RendererErrorCode::DEVICE_LOST) {
                    sawDeviceLostFailure = true;
                }
            }
        }
        EXPECT_TRUE(sawDeviceLostFailure);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (orchestrator->GetState() != OrchestratorState::FAILED && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        EXPECT_EQ(orchestrator->GetState(), OrchestratorState::FAILED);

        auto afterPkt      = std::make_unique<FramePacket>();
        afterPkt->sequence = 2u;
        const auto after   = orchestrator->TrySubmit(afterPkt);
        EXPECT_EQ(after.status, PacketSubmitStatus::REJECTED);
        EXPECT_NE(afterPkt, nullptr);

        orchestrator->RequestShutdown();
        orchestrator->Join();
        EXPECT_EQ(orchestrator->GetState(), OrchestratorState::STOPPED);
        const auto stopEvents = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
            return std::holds_alternative<RendererStopped>(ev);
        });
        EXPECT_TRUE(std::any_of(stopEvents.begin(), stopEvents.end(), [](const RendererEvent &ev) {
            return std::holds_alternative<RendererStopped>(ev);
        }));

        orchestrator.reset();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().images, 0u);
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(UnifiedDeviceLost, EncodeFailedWithDeviceLostCauseTransitionsToFailed)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        backend.SetNextContextInjection(ContextErrorInjection{
            .point         = InjectedFailurePoint::COLLECT_ENCODE_FAILED,
            .triggerAtCall = 1u,
            .error         = FrameError{FrameErrorCode::ENCODE_FAILED, "cmd buffer lost", GpuError{GpuErrorCode::DEVICE_LOST, -4}},
        });

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

        const auto events = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
            return std::holds_alternative<RendererFailure>(ev);
        });

        bool sawDeviceLostFailure = false;
        for (const auto &ev : events) {
            if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                if (fail->packetSequence == 1u && fail->error.code == RendererErrorCode::DEVICE_LOST) {
                    sawDeviceLostFailure = true;
                }
            }
        }
        EXPECT_TRUE(sawDeviceLostFailure);
        orchestrator->RequestShutdown();
        orchestrator->Join();
        EXPECT_EQ(orchestrator->GetState(), OrchestratorState::STOPPED);
    }

    TEST(UnifiedDeviceLost, CompileAndBeginSlotWithDeviceLostCauseTransitionCleanly)
    {
        const std::array<ContextErrorInjection, 2> cases = {
            ContextErrorInjection{
                InjectedFailurePoint::COMPILE, 1u, FrameError{FrameErrorCode::COMPILE_FAILED, "compile lost", GpuError{GpuErrorCode::DEVICE_LOST, -4}}},
            ContextErrorInjection{
                InjectedFailurePoint::BEGIN_SLOT, 1u, FrameError{FrameErrorCode::INVALID_STATE, "slot lost", GpuError{GpuErrorCode::DEVICE_LOST, -4}}},
        };

        for (size_t idx = 0; idx < cases.size(); ++idx) {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteOnSubmit = true;
            InstrumentedBackend backend(cfg);
            backend.SetNextContextInjection(cases[idx]);

            auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes)) << "case=" << idx;
            auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

            const ViewportId      vp{0u, 1u};
            const RenderFeatureId featId{0u, 1u};
            auto                  feature = std::make_shared<VaryingClearFeature>(vp);

            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED) << "case=" << idx;

            const auto events = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
                return std::holds_alternative<RendererFailure>(ev);
            });
            bool sawLost = false;
            for (const auto &ev : events) {
                if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                    if (fail->error.code == RendererErrorCode::DEVICE_LOST) {
                        sawLost = true;
                    }
                }
            }
            EXPECT_TRUE(sawLost) << "case=" << idx;
            orchestrator->RequestShutdown();
            orchestrator->Join();
            EXPECT_EQ(orchestrator->GetState(), OrchestratorState::STOPPED) << "case=" << idx;
        }
    }

    TEST(UnifiedDeviceLost, MultipleQueuedPacketsAllReceiveDeviceLostFailureBeforeStopped)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        backend.SetNextContextInjection(ContextErrorInjection{
            .point         = InjectedFailurePoint::SUBMIT_REJECTED,
            .triggerAtCall = 1u,
            .error         = FrameError{FrameErrorCode::SUBMIT_REJECTED, "queued submit lost", GpuError{GpuErrorCode::DEVICE_LOST, -4}},
        });

        FrameOrchestratorInit init;
        init.inflightFrames    = 2u;
        init.maxPendingPackets = 4u;
        auto orchRes           = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        // Hold Frame 1 in encode briefly so Frame 2 is already accepted in queue when Frame 1 hits DEVICE_LOST at Submit.
        auto *ctx = backend.LastContext();
        ASSERT_NE(ctx, nullptr);
        ctx->HoldNextDispatch(1u);
        ScopedReleaseHeld releaseHeldGuard{ctx};

        auto pkt1      = std::make_unique<FramePacket>();
        pkt1->sequence = 1u;
        pkt1->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt1->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        pkt1->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        ASSERT_EQ(orchestrator->TrySubmit(pkt1).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(ctx->WaitUntilHeld());

        auto pkt2      = std::make_unique<FramePacket>();
        pkt2->sequence = 2u;
        pkt2->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        const auto r2  = orchestrator->TrySubmit(pkt2);
        ASSERT_EQ(r2.status, PacketSubmitStatus::ACCEPTED);

        ctx->ReleaseHeld();

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (orchestrator->GetState() != OrchestratorState::FAILED && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        EXPECT_EQ(orchestrator->GetState(), OrchestratorState::FAILED);

        orchestrator->RequestShutdown();
        orchestrator->Join();

        const auto events = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
            return std::holds_alternative<RendererStopped>(ev);
        });

        std::set<uint64_t> failedSeqs;
        for (const auto &ev : events) {
            if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                EXPECT_EQ(fail->error.code, RendererErrorCode::DEVICE_LOST);
                failedSeqs.insert(fail->packetSequence);
            }
        }
        EXPECT_TRUE(failedSeqs.contains(1u));
        EXPECT_TRUE(failedSeqs.contains(2u));
        EXPECT_EQ(orchestrator->GetState(), OrchestratorState::STOPPED);
    }

    TEST(UnifiedDeviceLost, NonDeviceLostSubmitRejectionDoesNotMisclassifyAsDeviceLost)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        backend.SetNextContextInjection(ContextErrorInjection{
            .point         = InjectedFailurePoint::SUBMIT_REJECTED,
            .triggerAtCall = 1u,
            .error         = FrameError{FrameErrorCode::SUBMIT_REJECTED, "non-lost error", GpuError{GpuErrorCode::NATIVE_ERROR, -1}},
        });

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
        pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

        const auto events = DrainUntilEvent(*orchestrator, nullptr, [](const RendererEvent &ev) {
            return std::holds_alternative<RendererFailure>(ev) || std::holds_alternative<FrameCompleted>(ev);
        });
        for (const auto &ev : events) {
            if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                EXPECT_NE(fail->error.code, RendererErrorCode::DEVICE_LOST);
            }
        }

        orchestrator->RequestShutdown();
        orchestrator->Join();
    }

    // -------------------------------------------------------------------------
    // 4. Zero-copy PreparedFrame & pooled FrozenFrameGraph safety
    // -------------------------------------------------------------------------

    TEST(PooledGraphAndPreparedFrame, RetainedFrozenFrameGraphSurvivesSlotWrapsAndSteadyStateReusesPool)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        FrameOrchestratorInit init;
        init.inflightFrames = 2u;
        auto orchRes        = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        auto *ctx = backend.LastContext();
        ASSERT_NE(ctx, nullptr);
        ctx->SetRetainFirstCompiledGraph(true);

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);

        // Frame 1: capture external shared_ptr<const FrozenFrameGraph>.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            (void)DrainUntilEvent(*orchestrator, &backend, [](const RendererEvent &ev) {
                const auto *done = std::get_if<FrameCompleted>(&ev);
                return done != nullptr && done->sequence == 1u;
            });
        }

        std::shared_ptr<const FrozenFrameGraph> retained = ctx->GetRetainedFirstGraph();
        ASSERT_NE(retained, nullptr);
        const uint64_t    id1          = retained->GetId();
        const size_t      passes1      = retained->GetData().passes.size();
        const size_t      images1      = retained->GetData().images.size();
        const size_t      buffers1     = retained->GetData().buffers.size();
        ASSERT_GE(passes1, 1u);
        std::string firstClearLabel;
        float       firstClearR = -1.f;
        for (const auto &pass : retained->GetData().passes) {
            if (const auto *clr = std::get_if<ClearImagePass>(&pass)) {
                firstClearLabel = clr->profileLabel;
                firstClearR     = clr->color.color.float32[0];
            }
        }
        ASSERT_FALSE(firstClearLabel.empty());
        (void)ctx->TakeObservedGraphPointers();

        // Run 20 subsequent frames (10 full slot wraps for inflightFrames=2) while holding `retained`.
        for (uint64_t seq = 2u; seq <= 21u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            (void)DrainUntilEvent(*orchestrator, &backend, [seq](const RendererEvent &ev) {
                const auto *done = std::get_if<FrameCompleted>(&ev);
                return done != nullptr && done->sequence == seq;
            });

            // Retained graph MUST remain bit-for-bit intact with zero clobbering.
            EXPECT_EQ(retained->GetId(), id1);
            EXPECT_EQ(retained->GetData().passes.size(), passes1);
            EXPECT_EQ(retained->GetData().images.size(), images1);
            EXPECT_EQ(retained->GetData().buffers.size(), buffers1);
        }

        // Verify last ClearImagePass inside retained graph still has Frame 1's label and color.
        std::string retainedLabelAfter;
        float       retainedRAfter = -1.f;
        for (const auto &pass : retained->GetData().passes) {
            if (const auto *clr = std::get_if<ClearImagePass>(&pass)) {
                retainedLabelAfter = clr->profileLabel;
                retainedRAfter     = clr->color.color.float32[0];
            }
        }
        EXPECT_EQ(retainedLabelAfter, firstClearLabel);
        EXPECT_NEAR(retainedRAfter, firstClearR, 1e-5f);

        // No later frame may have aliased `retained.get()` while it was still externally held.
        const auto ptrsWhileHeld = ctx->TakeObservedGraphPointers();
        for (const auto *ptr : ptrsWhileHeld) {
            EXPECT_NE(ptr, retained.get());
        }

        // Release external retention and verify steady-state frames reuse pooled FrozenFrameGraph storage.
        ctx->ClearRetainedFirstGraph();
        retained.reset();

        for (uint64_t seq = 22u; seq <= 35u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            (void)DrainUntilEvent(*orchestrator, &backend, [seq](const RendererEvent &ev) {
                const auto *done = std::get_if<FrameCompleted>(&ev);
                return done != nullptr && done->sequence == seq;
            });
        }
        const auto steadyPtrs = ctx->TakeObservedGraphPointers();
        ASSERT_GE(steadyPtrs.size(), 10u);
        std::set<const FrozenFrameGraph *> uniqueSteadyPtrs(steadyPtrs.begin(), steadyPtrs.end());
        EXPECT_LE(uniqueSteadyPtrs.size(), 4u);

        orchestrator->RequestShutdown();
        orchestrator->Join();
    }

    TEST(PooledGraphAndPreparedFrame, OverlappedPrepareAndEncodePreservesPreparedFrameWithoutCorruption)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        FrameOrchestratorInit init;
        init.inflightFrames     = 2u;
        init.maxInflightEncodes = 2u;
        init.maxPendingPackets  = 4u;
        init.prepareWorkers     = 2u;
        init.encodeWorkers      = 1u;

        auto orchRes = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  feature = std::make_shared<VaryingClearFeature>(vp);
        auto                  mesh    = host->CreateMesh(MakeSimpleTriangleMesh(1.f), Uuid::Create(), 1u);
        auto                  mat     = host->CreateMaterialWithData(MakeSimpleMaterialData(), Uuid::Create(), 1u, 1u);
        auto                  inst    = mat.GetDefaultInstance();
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_TRUE(inst.IsValid());

        // Frame 1: create 10 visible entities and complete warm-up.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("overlap_scene")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{64u, 64u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
            vd.cameraPosition = Vector3{0.f, 0.f, 20.f};
            vd.view           = MakeTranslation(0.f, 0.f, -20.f);
            pkt->commands.push_back(CreateView{view, vd});
            for (uint32_t i = 0; i < 10u; ++i) {
                CreateRenderEntity ent;
                ent.id    = RenderEntityRef{scene, RenderEntityId{i, 1u}};
                ent.world = MakeTranslation(static_cast<float>(i) * 0.5f - 2.5f, 0.f, 0.f);
                ent.mesh  = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
                pkt->commands.push_back(std::move(ent));
            }
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, feature->GetName(), feature});
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            (void)DrainUntilEvent(*orchestrator, &backend, [](const RendererEvent &ev) {
                const auto *done = std::get_if<FrameCompleted>(&ev);
                return done != nullptr && done->sequence == 1u;
            });
        }

        // Hold Frame 2 in actively encoding state while Frame 3 adds 15 more entities (total 25) and prepares concurrently.
        auto *ctx = backend.LastContext();
        ASSERT_NE(ctx, nullptr);
        ctx->HoldNextDispatch(ctx->DispatchCount() + 1u);
        ScopedReleaseHeld releaseHeldGuard{ctx};

        {
            auto pkt         = std::make_unique<FramePacket>();
            pkt->sequence    = 2u;
            pkt->timeSeconds = 2.0;
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(ctx->WaitUntilHeld());
        }

        {
            auto pkt         = std::make_unique<FramePacket>();
            pkt->sequence    = 3u;
            pkt->timeSeconds = 3.0;
            for (uint32_t i = 10u; i < 25u; ++i) {
                CreateRenderEntity ent;
                ent.id    = RenderEntityRef{scene, RenderEntityId{i, 1u}};
                ent.world = MakeTranslation(static_cast<float>(i - 10u) * 0.3f - 2.f, 1.f, 0.f);
                ent.mesh  = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
                pkt->commands.push_back(std::move(ent));
            }
            pkt->extensions.push_back(MakeFeaturePayload(feature->GetName(), {vp}));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
        }

        // Let Prepare(3) overlap Encode(2), then release Encode(2).
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ctx->ReleaseHeld();

        (void)DrainUntilEvent(*orchestrator, &backend, [](const RendererEvent &ev) {
            const auto *done = std::get_if<FrameCompleted>(&ev);
            return done != nullptr && done->sequence == 3u;
        });

        const auto refs = feature->GetObservedPreparedRefs();
        ASSERT_GE(refs.size(), 3u);
        EXPECT_EQ(refs[1]->packetSequence, 2u);
        EXPECT_DOUBLE_EQ(refs[1]->timeSeconds, 2.0);
        EXPECT_EQ(refs[1]->views[0].preparedDraws.size(), 10u);
        EXPECT_EQ(refs[2]->packetSequence, 3u);
        EXPECT_DOUBLE_EQ(refs[2]->timeSeconds, 3.0);
        EXPECT_EQ(refs[2]->views[0].preparedDraws.size(), 25u);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        mesh = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
    }

    // -------------------------------------------------------------------------
    // 5. Intra-frame ViewOutputRef & multi-orchestrator sharing one backend
    // -------------------------------------------------------------------------

    TEST(SharedViewOutput, IntraFrameViewOutputRefAndTwoOrchestratorsSharingOneBackend)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = true;
        InstrumentedBackend backend(cfg);

        // Two independent FrameOrchestrators sharing one IRenderBackend (independent IFrameContexts).
        FrameOrchestratorInit sharedInit;
        sharedInit.maxPendingPackets = 8u;
        auto prodRes                 = FrameOrchestrator::Create(backend, sharedInit);
        auto consRes                 = FrameOrchestrator::Create(backend, sharedInit);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(prodRes));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(consRes));
        auto prodOrch = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(prodRes));
        auto consOrch = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(consRes));

        // Intra-frame ViewOutputRef check on prodOrch: Viewport 0 produces, feature resolves ViewOutputRef{vp0}.
        class IntraViewOutputProbe final : public IFrameGraphFeature {
        public:
            explicit IntraViewOutputProbe(ViewportId vpA, ViewportId vpB) : producerVp(vpA), consumerVp(vpB) {}
            Name GetName() const override { return Name("blind.view_output.probe"); }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &) override
            {
                const auto outA = context.GetOutput(producerVp);
                const auto outB = context.GetOutput(consumerVp);
                if (!outA || !outB) {
                    return FrameOperationComplete{};
                }
                ClearImagePass clearA;
                clearA.image      = outA->color;
                clearA.color      = ClearValue(0.4f, 0.5f, 0.6f, 1.f);
                clearA.sideEffect = true;
                (void)context.ClearImage(clearA);
                (void)context.Export(outA->color);

                const auto resolvedValid   = context.ResolveViewOutput(ViewOutputRef{producerVp, outA->revision});
                const auto resolvedInvalid = context.ResolveViewOutput(ViewOutputRef{ViewportId{999u, 1u}, 0u});
                resolvedValidOk.store(resolvedValid.has_value(), std::memory_order_relaxed);
                resolvedInvalidEmpty.store(!resolvedInvalid.has_value(), std::memory_order_relaxed);

                ClearImagePass clearB;
                clearB.image      = outB->color;
                clearB.color      = ClearValue(0.1f, 0.1f, 0.1f, 1.f);
                clearB.sideEffect = true;
                (void)context.ClearImage(clearB);
                return context.Export(outB->color);
            }

            std::atomic<bool> resolvedValidOk{false};
            std::atomic<bool> resolvedInvalidEmpty{false};

        private:
            ViewportId producerVp;
            ViewportId consumerVp;
        };

        const ViewportId      vp0{0u, 1u};
        const ViewportId      vp1{1u, 1u};
        const RenderFeatureId feat0{0u, 1u};
        auto                  intraProbe = std::make_shared<IntraViewOutputProbe>(vp0, vp1);
        auto                  consFeat   = std::make_shared<VaryingClearFeature>(vp0, "blind.consumer.clear");

        std::vector<RendererEvent> prodEvents;
        std::vector<RendererEvent> consEvents;
        for (uint64_t seq = 1u; seq <= 6u; ++seq) {
            auto pPkt      = std::make_unique<FramePacket>();
            pPkt->sequence = seq;
            if (seq == 1u) {
                pPkt->commands.push_back(CreateViewport{vp0, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{32u, 32u}, PixelFormat::RGBA8_UNORM}});
                pPkt->commands.push_back(CreateViewport{vp1, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{32u, 32u}, PixelFormat::RGBA8_UNORM}});
                pPkt->featureCommands.push_back(RegisterRenderFeature{feat0, intraProbe->GetName(), intraProbe});
            }
            pPkt->extensions.push_back(MakeFeaturePayload(intraProbe->GetName(), {vp0, vp1}));
            ASSERT_EQ(SubmitWithBusyRetry(*prodOrch, pPkt, &prodEvents).status, PacketSubmitStatus::ACCEPTED);

            auto cPkt      = std::make_unique<FramePacket>();
            cPkt->sequence = seq;
            if (seq == 1u) {
                cPkt->commands.push_back(CreateViewport{vp0, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{32u, 32u}, PixelFormat::RGBA8_UNORM}});
                cPkt->featureCommands.push_back(RegisterRenderFeature{feat0, consFeat->GetName(), consFeat});
            }
            cPkt->extensions.push_back(MakeFeaturePayload(consFeat->GetName(), {vp0}));
            ASSERT_EQ(SubmitWithBusyRetry(*consOrch, cPkt, &consEvents).status, PacketSubmitStatus::ACCEPTED);
        }

        auto sawCompletedSeq = [](const std::vector<RendererEvent> &list, uint64_t targetSeq) {
            for (const auto &ev : list) {
                if (const auto *done = std::get_if<FrameCompleted>(&ev); done && done->sequence >= targetSeq) {
                    return true;
                }
            }
            return false;
        };
        if (!sawCompletedSeq(prodEvents, 6u)) {
            (void)DrainUntilEvent(*prodOrch, nullptr, [](const RendererEvent &ev) {
                const auto *done = std::get_if<FrameCompleted>(&ev);
                return done != nullptr && done->sequence == 6u;
            });
        }
        if (!sawCompletedSeq(consEvents, 6u)) {
            (void)DrainUntilEvent(*consOrch, nullptr, [](const RendererEvent &ev) {
                const auto *done = std::get_if<FrameCompleted>(&ev);
                return done != nullptr && done->sequence == 6u;
            });
        }

        EXPECT_TRUE(intraProbe->resolvedValidOk.load(std::memory_order_relaxed));
        EXPECT_TRUE(intraProbe->resolvedInvalidEmpty.load(std::memory_order_relaxed));

        prodOrch->RequestShutdown();
        consOrch->RequestShutdown();
        prodOrch->Join();
        consOrch->Join();
        prodOrch.reset();
        consOrch.reset();
        backend.ReclaimRetired();

        EXPECT_EQ(backend.Mock().GetActiveFrameContextCount(), 0u);
        const auto live = backend.Mock().GetLiveResourceCounts();
        EXPECT_EQ(live.buffers, 0u);
        EXPECT_EQ(live.images, 0u);
        EXPECT_EQ(live.shaders, 0u);
    }

} // namespace sky::aurora::blind_test
