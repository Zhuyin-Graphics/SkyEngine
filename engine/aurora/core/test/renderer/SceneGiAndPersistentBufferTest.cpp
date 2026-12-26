#include <gtest/gtest.h>

#include "FrameOrchestrator.h"
#include "graph/FrameComposer.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/SceneGi.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <common/MockRenderBackend.h>
#include <core/math/Matrix4.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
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

        MeshGeometryData MakeCubeMesh(float halfExtent)
        {
            const float                  h   = halfExtent;
            const std::array<Vector3, 8> pos = {
                Vector3{-h, -h, -h}, Vector3{h, -h, -h}, Vector3{h, h, -h}, Vector3{-h, h, -h},
                Vector3{-h, -h, h},  Vector3{h, -h, h},  Vector3{h, h, h},  Vector3{-h, h, h},
            };
            const std::array<uint32_t, 36> idx = {
                0u, 1u, 2u, 0u, 2u, 3u, 4u, 6u, 5u, 4u, 7u, 6u, 0u, 4u, 5u, 0u, 5u, 1u,
                2u, 6u, 7u, 2u, 7u, 3u, 0u, 3u, 7u, 0u, 7u, 4u, 1u, 5u, 6u, 1u, 6u, 2u,
            };
            MeshBuilder builder;
            builder.SetPositions(pos).SetIndices(idx).AddSubMesh(0u, static_cast<uint32_t>(idx.size()));
            auto built = builder.Build();
            EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
            return std::get<MeshGeometryData>(std::move(built));
        }

        class ScopedShaderCompiler final {
        public:
            explicit ScopedShaderCompiler(IShaderCompiler *compilerPtr)
                : compiler(compilerPtr), previous(ShaderCompilerFactory::Get().GetCompiler()),
                  prevMemCache(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
            {
                ShaderCacheService::Get().ResetForTesting();
                ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
                ShaderCompilerFactory::Get().Register(compiler);
            }

            ~ScopedShaderCompiler()
            {
                ShaderCompilerFactory::Get().Unregister(compiler);
                if (previous != nullptr) {
                    ShaderCompilerFactory::Get().Register(previous);
                }
                ShaderCacheService::Get().ResetForTesting();
                ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(prevMemCache);
            }

            ScopedShaderCompiler(const ScopedShaderCompiler &)            = delete;
            ScopedShaderCompiler &operator=(const ScopedShaderCompiler &) = delete;

        private:
            IShaderCompiler *compiler     = nullptr;
            IShaderCompiler *previous     = nullptr;
            bool             prevMemCache = false;
        };

        std::shared_ptr<ShaderFileSystem> MakeAuroraShaderFileSystem()
        {
            auto fs = std::make_shared<ShaderFileSystem>();
            fs->AddSearchPath(AURORA_SHADER_ASSET_DIR);
            return fs;
        }

        std::shared_ptr<const RenderMaterialData> CompileLitMaterialData(const ShaderResources &shaderRes)
        {
            ShaderTechnique req;
            req.vertex   = ShaderRef{"aurora/materials/Lit.slang", "VSMain"};
            req.fragment = ShaderRef{"aurora/materials/Lit.slang", "FSMain"};

            auto compiled = CompileShaderTechnique(shaderRes, API::VULKAN, req, nullptr, ShaderCompilerFactory::Get().Acquire(true));
            EXPECT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled))
                << (std::holds_alternative<RendererError>(compiled) ? std::get<RendererError>(compiled).message : "");
            if (!std::holds_alternative<RenderTechniqueData>(compiled)) {
                return nullptr;
            }

            RenderTechniqueData program = std::get<RenderTechniqueData>(std::move(compiled));
            program.depth               = RasterDepthState{.test = true, .write = true, .compare = CompareOp::LESS_OR_EQUAL};
            program.cullMode            = CullModeFlagBits::BACK;
            if (program.reflection.vertexInputs.empty() && program.vertex) {
                program.reflection.vertexInputs = program.vertex->reflection.vertexInputs;
            }

            const auto shaderErr = ValidateFrameShader(program);
            EXPECT_FALSE(shaderErr.has_value()) << (shaderErr ? shaderErr->message : "");

            std::string err;
            auto        matData = std::make_shared<RenderMaterialData>();
            EXPECT_TRUE(BuildMaterialSchema(program.reflection, program.variantSchema, matData->schema, err)) << err;
            EXPECT_NE(matData->schema.set2Layout.FindField(Name("tint")), nullptr);
            EXPECT_NE(matData->schema.set2Layout.FindField(Name("surface")), nullptr);

            RenderMaterialTechnique tech;
            tech.tag            = Name("opaque");
            tech.program        = std::move(program);
            tech.parameters.set = 2u;
            tech.parameters.values.push_back(RenderMaterialValue{Name("tint"), MakeShaderData<Vector4>(Vector4{0.8f, 0.7f, 0.6f, 1.f})});
            tech.parameters.values.push_back(RenderMaterialValue{Name("surface"), MakeShaderData<Vector4>(Vector4{0.6f, 0.0f, 0.0f, 1.f})});

            MaterialOverrideInput defaults;
            for (const auto &val : tech.parameters.values) {
                defaults.fields.emplace_back(val.name, val.value);
            }
            const auto packed = MaterialBinder::PackDefaultBlob(matData->schema.set2Layout, defaults);
            EXPECT_TRUE(std::holds_alternative<MaterialParamBlob>(packed));

            matData->techniques.push_back(std::move(tech));
            return matData;
        }

        // Audits persistent buffer creation, destruction, and EnqueueRetire counts over MockRenderBackend.
        class AuditingBackend final : public IRenderBackend {
        public:
            explicit AuditingBackend(MockRenderBackendConfig cfg = {}) : inner(std::move(cfg)) {}

            MockRenderBackend       &Mock() noexcept { return inner; }
            const MockRenderBackend &Mock() const noexcept { return inner; }

            void ResetCounters()
            {
                std::lock_guard lock(mutex);
                bufferCreateCount               = 0u;
                gpuOnlyStorageBufferCreateCount = 0u;
                bufferDestroyCount              = 0u;
                enqueueRetireCount              = 0u;
                destroyedBuffers.clear();
            }

            uint32_t GpuOnlyStorageBufferCreateCount() const noexcept
            {
                std::lock_guard lock(mutex);
                return gpuOnlyStorageBufferCreateCount;
            }
            bool WasBufferDestroyed(BufferHandle h) const
            {
                std::lock_guard lock(mutex);
                return destroyedBuffers.contains(h);
            }

            API                        GetAPI() const noexcept override { return inner.GetAPI(); }
            const AdapterInfo         &GetAdapterInfo() const noexcept override { return inner.GetAdapterInfo(); }
            const BackendCapabilities &GetCapabilities() const noexcept override { return inner.GetCapabilities(); }
            PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept override
            {
                return inner.GetFormatFeatureFlags(format);
            }

            std::variant<FrameError, BufferHandle> CreateBuffer(const BackendBufferDesc &desc) noexcept override
            {
                const auto res = inner.CreateBuffer(desc);
                if (std::holds_alternative<BufferHandle>(res)) {
                    std::lock_guard lock(mutex);
                    ++bufferCreateCount;
                    if (desc.memory == MemoryType::GPU_ONLY && desc.usage.TestBit(BufferUsageFlagBit::STORAGE)) {
                        ++gpuOnlyStorageBufferCreateCount;
                    }
                }
                return res;
            }

            FrameOperationResult DestroyBuffer(BufferHandle handle) noexcept override
            {
                const auto res = inner.DestroyBuffer(handle);
                if (std::holds_alternative<FrameOperationComplete>(res)) {
                    std::lock_guard lock(mutex);
                    ++bufferDestroyCount;
                    destroyedBuffers.insert(handle);
                }
                return res;
            }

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
                return inner.CreateFrameContext(init);
            }

            std::variant<FrameError, UploadStaging> AcquireUploadStaging(uint64_t size, uint64_t alignment) noexcept override
            {
                return inner.AcquireUploadStaging(size, alignment);
            }
            FrameOperationResult ReleaseUploadStaging(uint64_t stagingToken) noexcept override { return inner.ReleaseUploadStaging(stagingToken); }
            std::variant<FrameError, SyncPoint> SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue) noexcept override
            {
                return inner.SubmitUploads(commands, preferredQueue);
            }
            UploadStatus QueryUpload(SyncPoint point) const noexcept override { return inner.QueryUpload(point); }
            TimelineId   GetUploadTimelineId() const noexcept override { return inner.GetUploadTimelineId(); }
            uint64_t AddUploadCompletionListener(std::function<void()> callback) override
            {
                return inner.AddUploadCompletionListener(std::move(callback));
            }
            void RemoveUploadCompletionListener(uint64_t listenerId) noexcept override
            {
                inner.RemoveUploadCompletionListener(listenerId);
            }

            RetireSet CaptureRetireSet() const noexcept override { return inner.CaptureRetireSet(); }
            bool      IsRetired(const RetireSet &retireSet) const noexcept override { return inner.IsRetired(retireSet); }
            bool      IsPointCompleted(SyncPoint point) const noexcept override { return inner.IsPointCompleted(point); }

            void EnqueueRetire(RetireSet retireSet, std::function<void()> releaser) override
            {
                {
                    std::lock_guard lock(mutex);
                    ++enqueueRetireCount;
                }
                inner.EnqueueRetire(std::move(retireSet), std::move(releaser));
            }

            size_t ReclaimRetired() noexcept override { return inner.ReclaimRetired(); }

            bool SetTransientAliasingMode(TransientAliasingMode mode) noexcept override { return inner.SetTransientAliasingMode(mode); }
            TransientAliasingMode GetTransientAliasingMode() const noexcept override { return inner.GetTransientAliasingMode(); }
            void WaitIdle() noexcept override { inner.WaitIdle(); }

        private:
            MockRenderBackend      inner;
            mutable std::mutex     mutex;
            uint32_t               bufferCreateCount               = 0u;
            uint32_t               gpuOnlyStorageBufferCreateCount = 0u;
            uint32_t               bufferDestroyCount              = 0u;
            uint32_t               enqueueRetireCount              = 0u;
            std::set<BufferHandle> destroyedBuffers;
        };

        FrameExtensionPayload MakeFeaturePayload(Name feature, ViewportId vp)
        {
            FrameExtensionPayload payload;
            payload.feature = feature;
            payload.outputs = {vp};
            return payload;
        }

        bool WaitOrchestratorSequence(FrameOrchestrator        &orchestrator,
                                      MockRenderBackend        *manualCompleteMock,
                                      uint64_t                  targetSequence,
                                      std::chrono::milliseconds timeout = std::chrono::milliseconds(8000))
        {
            const auto                    deadline = std::chrono::steady_clock::now() + timeout;
            std::array<RendererEvent, 32> events;
            while (std::chrono::steady_clock::now() < deadline) {
                if (manualCompleteMock != nullptr) {
                    const uint64_t lastSub = manualCompleteMock->GetLastSubmittedSerial();
                    if (lastSub > 0u) {
                        manualCompleteMock->CompleteUpTo(lastSub);
                    }
                }
                const size_t n = orchestrator.PollEvents(events);
                for (size_t i = 0; i < n; ++i) {
                    if (const auto *done = std::get_if<FrameCompleted>(&events[i])) {
                        if (done->sequence >= targetSequence) {
                            return true;
                        }
                    }
                    if (const auto *fail = std::get_if<RendererFailure>(&events[i])) {
                        ADD_FAILURE() << "Unexpected RendererFailure seq=" << fail->packetSequence << " msg=" << fail->error.message;
                        return false;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return false;
        }

    } // namespace

    // -------------------------------------------------------------------------
    // 1. FramePersistentBuffer lifecycle
    // -------------------------------------------------------------------------

    TEST(FramePersistentBufferContract, CreateImportBorrowerPinAndRetireOnDestroy)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        AuditingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        class PersistentBufferProbeFeature final : public IFrameGraphFeature {
        public:
            explicit PersistentBufferProbeFeature(ViewportId targetVp) : viewport(targetVp) {}
            Name GetName() const override { return Name("blind.persistent_buf.probe"); }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &) override
            {
                const uint64_t seq = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;

                if (seq == 1u) {
                    // Reject zero-sized persistent buffer creation and default-constructed import.
                    Buffer::Descriptor zeroDesc;
                    zeroDesc.size  = 0u;
                    zeroDesc.usage = BufferUsageFlagBit::STORAGE;
                    zeroSizeRejected.store(std::holds_alternative<FrameError>(context.CreatePersistentBuffer(zeroDesc)), std::memory_order_relaxed);
                    FramePersistentBuffer emptyBuf;
                    invalidImportRejected.store(std::holds_alternative<FrameError>(context.ImportPersistentBuffer(emptyBuf)),
                                                std::memory_order_relaxed);

                    Buffer::Descriptor validDesc;
                    validDesc.size   = 4096u;
                    validDesc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
                    validDesc.memory = MemoryType::GPU_ONLY;
                    auto created     = context.CreatePersistentBuffer(validDesc);
                    if (auto *pb = std::get_if<FramePersistentBuffer>(&created)) {
                        persistentBuf = std::move(*pb);
                        createdValid.store(persistentBuf.IsValid() && persistentBuf.GetHandle().IsValid() && persistentBuf.GetSize() == 4096u &&
                                               !persistentBuf.HasBorrowers(),
                                           std::memory_order_relaxed);
                        createdHandle = persistentBuf.GetHandle();
                    }

                    // Second persistent buffer is intentionally not imported in Frame 2 to verify idle reclamation.
                    Buffer::Descriptor unborrowedDesc;
                    unborrowedDesc.size   = 2048u;
                    unborrowedDesc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
                    unborrowedDesc.memory = MemoryType::GPU_ONLY;
                    auto createdUnborrowed = context.CreatePersistentBuffer(unborrowedDesc);
                    if (auto *pb = std::get_if<FramePersistentBuffer>(&createdUnborrowed)) {
                        unborrowedBuf    = std::move(*pb);
                        unborrowedHandle = unborrowedBuf.GetHandle();
                    }
                }

                if (persistentBuf.IsValid() && seq <= 2u) {
                    auto imported = context.ImportPersistentBuffer(persistentBuf, CopyBufferState::SHADER_READ);
                    if (const auto *imp = std::get_if<FrameImportedBuffer>(&imported)) {
                        if (seq == 1u) {
                            firstFrameInitialized.store(imp->initialized, std::memory_order_relaxed);
                            const std::array<std::byte, 16> zeros{};
                            const auto up = context.Upload(zeros, BufferUsageFlagBit::TRANSFER_SRC, 16u);
                            if (const auto *range = std::get_if<RasterBufferRange>(&up)) {
                                BufferCopyPass cp;
                                cp.source            = range->buffer;
                                cp.destination       = imp->buffer;
                                cp.sourceOffset      = range->offset;
                                cp.destinationOffset = 0u;
                                cp.size              = 16u;
                                cp.sideEffect        = true;
                                (void)context.Copy(cp);
                            }
                            (void)context.Export(GraphBufferExport{imp->buffer, 0u, 16u});
                        } else if (seq == 2u) {
                            secondFrameInitialized.store(imp->initialized, std::memory_order_relaxed);
                            (void)context.Export(GraphBufferExport{imp->buffer, 0u, 16u});
                        }
                        borrowersDuringImport.store(persistentBuf.HasBorrowers(), std::memory_order_relaxed);
                    }
                }

                if (const auto out = context.GetOutput(viewport)) {
                    ClearImagePass clear;
                    clear.image      = out->color;
                    clear.color      = ClearValue(0.1f, 0.2f, 0.3f, 1.f);
                    clear.sideEffect = true;
                    (void)context.ClearImage(clear);
                    (void)context.Export(out->color);
                }
                return FrameOperationComplete{};
            }

            void DropPersistentBuffer()
            {
                std::lock_guard lock(dropMutex);
                persistentBuf = FramePersistentBuffer{};
            }

            void DropUnborrowedBuffer()
            {
                std::lock_guard lock(dropMutex);
                unborrowedBuf = FramePersistentBuffer{};
            }

            bool         HasBorrowersNow() const noexcept { return persistentBuf.HasBorrowers(); }
            bool         HasUnborrowedBorrowersNow() const noexcept { return unborrowedBuf.HasBorrowers(); }
            BufferHandle CreatedHandle() const noexcept { return createdHandle; }
            BufferHandle UnborrowedHandle() const noexcept { return unborrowedHandle; }

            std::atomic<bool> zeroSizeRejected{false};
            std::atomic<bool> invalidImportRejected{false};
            std::atomic<bool> createdValid{false};
            std::atomic<bool> firstFrameInitialized{true};
            std::atomic<bool> secondFrameInitialized{false};
            std::atomic<bool> borrowersDuringImport{false};

        private:
            ViewportId            viewport;
            std::mutex            dropMutex;
            FramePersistentBuffer persistentBuf;
            FramePersistentBuffer unborrowedBuf;
            BufferHandle          createdHandle;
            BufferHandle          unborrowedHandle;
        };

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  probe = std::make_shared<PersistentBufferProbeFeature>(vp);

        // Frame 1: create & import persistent buffer; complete GPU frame 1.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeFeaturePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), 1u));
        }

        EXPECT_TRUE(probe->zeroSizeRejected.load());
        EXPECT_TRUE(probe->invalidImportRejected.load());
        EXPECT_TRUE(probe->createdValid.load());
        EXPECT_FALSE(probe->firstFrameInitialized.load());
        EXPECT_TRUE(probe->borrowersDuringImport.load());
        const BufferHandle persistentHandle = probe->CreatedHandle();
        const BufferHandle unborrowedHandle = probe->UnborrowedHandle();
        ASSERT_TRUE(persistentHandle.IsValid());
        ASSERT_TRUE(unborrowedHandle.IsValid());
        EXPECT_NE(persistentHandle, unborrowedHandle);
        EXPECT_TRUE(backend.GetBufferDesc(persistentHandle).has_value());
        EXPECT_TRUE(backend.GetBufferDesc(unborrowedHandle).has_value());

        // Frame 2: import persistentBuf again (initialized == true) and leave Frame 2 in flight on GPU.
        const uint64_t serialBefore2 = backend.Mock().GetLastSubmittedSerial();
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 2u;
            pkt->extensions.push_back(MakeFeaturePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
        }

        const auto waitSubmitDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (backend.Mock().GetLastSubmittedSerial() <= serialBefore2 && std::chrono::steady_clock::now() < waitSubmitDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const uint64_t serial2 = backend.Mock().GetLastSubmittedSerial();
        ASSERT_GT(serial2, serialBefore2);
        EXPECT_TRUE(probe->secondFrameInitialized.load());
        EXPECT_TRUE(probe->HasBorrowersNow());
        EXPECT_FALSE(probe->HasUnborrowedBorrowersNow());

        // Path 1 (KeepAlive): borrowed buffer stays alive inside Frame 2's graph until Frame 2 completes.
        probe->DropPersistentBuffer();
        backend.ReclaimRetired();
        EXPECT_FALSE(backend.WasBufferDestroyed(persistentHandle));
        EXPECT_TRUE(backend.GetBufferDesc(persistentHandle).has_value());

        // Path 2 (unborrowed idle buffer): zero in-flight GPU references allow immediate reclamation before Frame 2 completes.
        probe->DropUnborrowedBuffer();
        backend.ReclaimRetired();
        EXPECT_TRUE(backend.WasBufferDestroyed(unborrowedHandle));
        EXPECT_FALSE(backend.GetBufferDesc(unborrowedHandle).has_value());

        // Complete Frame 2 on GPU -> borrowed buffer destroys cleanly once Frame 2 retires.
        backend.Mock().CompleteUpTo(serial2);
        ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), 2u));
        backend.ReclaimRetired();
        EXPECT_TRUE(backend.WasBufferDestroyed(persistentHandle));
        EXPECT_FALSE(backend.GetBufferDesc(persistentHandle).has_value());

        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(FramePersistentBufferContract, CopyAndMoveSemanticsPreserveOwnershipUntilLastDrop)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = true;
        AuditingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));

        std::atomic<bool> copyMovePassed{false};
        BufferHandle      capturedHandle;

        class CopyMoveProbe final : public IFrameGraphFeature {
        public:
            CopyMoveProbe(ViewportId targetVp, std::atomic<bool> &okFlag, BufferHandle &outHandle)
                : viewport(targetVp), ok(okFlag), handleOut(outHandle)
            {
            }
            Name GetName() const override { return Name("blind.persistent_buf.copymove"); }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &) override
            {
                Buffer::Descriptor desc;
                desc.size   = 1024u;
                desc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
                desc.memory = MemoryType::GPU_ONLY;
                auto res    = context.CreatePersistentBuffer(desc);
                if (auto *buf = std::get_if<FramePersistentBuffer>(&res)) {
                    handleOut = buf->GetHandle();
                    FramePersistentBuffer copy(*buf);
                    FramePersistentBuffer moved(std::move(*buf));
                    const bool            movedFromCleared = !buf->IsValid() && !buf->GetHandle().IsValid() && !buf->HasBorrowers();
                    const bool            holdersMatch     = copy.IsValid() && moved.IsValid() && copy.GetHandle() == handleOut &&
                                                  moved.GetHandle() == handleOut && moved.GetSize() == 1024u;
                    copy = FramePersistentBuffer{};
                    ok.store(movedFromCleared && holdersMatch && moved.IsValid(), std::memory_order_relaxed);
                }
                if (const auto out = context.GetOutput(viewport)) {
                    ClearImagePass clear;
                    clear.image      = out->color;
                    clear.color      = ClearValue(0.f, 0.f, 0.f, 1.f);
                    clear.sideEffect = true;
                    (void)context.ClearImage(clear);
                    (void)context.Export(out->color);
                }
                return FrameOperationComplete{};
            }

        private:
            ViewportId         viewport;
            std::atomic<bool> &ok;
            BufferHandle      &handleOut;
        };

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        auto                  probe = std::make_shared<CopyMoveProbe>(vp, copyMovePassed, capturedHandle);

        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = 1u;
        pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
        pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
        pkt->extensions.push_back(MakeFeaturePayload(probe->GetName(), vp));
        ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), 1u));

        EXPECT_TRUE(copyMovePassed.load());
        ASSERT_TRUE(capturedHandle.IsValid());

        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_TRUE(backend.WasBufferDestroyed(capturedHandle));
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    // -------------------------------------------------------------------------
    // 2. SceneGiRenderer dynamic zero-leak (P0-10)
    // -------------------------------------------------------------------------

    TEST(SceneGiZeroLeak, DynamicMovingObjectsFor25FramesStabilizeBuffersAndCleanupOnDestroy)
    {
        ShaderCompilerSlang  slangCompiler;
        ScopedShaderCompiler compilerGuard(&slangCompiler);
        const auto           shaderFs = MakeAuroraShaderFileSystem();

        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = true;
        AuditingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderFeatureId sceneFeatId{1u, 1u};

        ShaderResources shaderRes;
        shaderRes.mode    = ShaderResourceMode::DEVELOPMENT;
        shaderRes.sources = shaderFs;
        auto pipeline     = CreateSceneRenderPipeline(Name("scene"), shaderRes, SceneRenderPipelineConfig{});
        ASSERT_NE(pipeline, nullptr);

        auto mesh = host->CreateMesh(MakeCubeMesh(0.75f), Uuid::Create(), 1u);
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
        auto mat  = host->CreateMaterialWithData(CompileLitMaterialData(shaderRes), Uuid::Create(), 1u, 1u);
        auto inst = mat.GetDefaultInstance();
        ASSERT_TRUE(inst.IsValid());

        SceneViewSettings viewSettings;
        viewSettings.hdr                = 1u;
        viewSettings.environmentEnabled = 0u;
        viewSettings.gi.SetEnabled(true);
        viewSettings.gi.method         = SceneGiMethod::PROBES;
        viewSettings.gi.origin         = Vector3{-8.f, -2.f, -12.f};
        viewSettings.gi.spacing        = 2.f;
        viewSettings.gi.countX         = 8u;
        viewSettings.gi.countY         = 4u;
        viewSettings.gi.countZ         = 8u;
        viewSettings.gi.probesPerFrame = 64u;
        viewSettings.gi.raysPerProbe   = 64u;
        const auto giErr               = ValidateSceneGi(viewSettings.gi);
        ASSERT_FALSE(giErr.has_value()) << giErr->message;

        auto makeViewPayload = [&]() {
            FrameExtensionPayload payload        = SceneViewInput(pipeline->GetName(), vp, viewSettings);
            payload.requireSceneGeometry         = (viewSettings.gi.enabled != 0u);
            payload.conservativeRasterVisibility = (viewSettings.tsaa.mode == SceneTsaaMode::TSAA);
            return payload;
        };

        // Frame 1: create scene, view, directional light, and 4 initial dynamic entities.
        uint32_t entityCount = 4u;
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("gi_dynamic_scene")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{64u, 64u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 100.f);
            vd.cameraPosition = Vector3{0.f, 1.f, 4.f};
            vd.view           = MakeTranslation(0.f, -1.f, -4.f);
            pkt->commands.push_back(CreateView{view, vd});

            CreateRenderEntity sun;
            sun.id = RenderEntityRef{scene, RenderEntityId{100u, 1u}};
            RenderLightDesc light;
            light.kind       = RenderLightKind::DIRECTIONAL;
            light.color      = Vector3{1.f, 0.98f, 0.95f};
            light.intensity  = 3.f;
            light.direction  = Vector3{-0.3f, -0.9f, -0.2f};
            light.castShadow = false;
            sun.light        = light;
            pkt->commands.push_back(std::move(sun));

            for (uint32_t i = 0; i < entityCount; ++i) {
                CreateRenderEntity ent;
                ent.id    = RenderEntityRef{scene, RenderEntityId{i, 1u}};
                ent.world = MakeTranslation(static_cast<float>(i) * 1.5f - 2.25f, 0.f, -6.f);
                ent.mesh  = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
                pkt->commands.push_back(std::move(ent));
            }
            pkt->featureCommands.push_back(RegisterRenderFeature{sceneFeatId, pipeline->GetName(), pipeline});
            pkt->extensions.push_back(makeViewPayload());
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), 1u));
        }

        // Move dynamic objects every frame for 25 consecutive frames; grow count at frame 15 to exercise 1.5x growth.
        std::vector<uint32_t> liveBufferHistory;
        liveBufferHistory.reserve(25u);
        uint32_t steadyBufferCreatesWindowA = 0u;
        uint32_t steadyBufferCreatesWindowB = 0u;

        for (uint64_t seq = 2u; seq <= 26u; ++seq) {
            if (seq == 7u || seq == 20u) {
                backend.ResetCounters();
            }

            auto pkt         = std::make_unique<FramePacket>();
            pkt->sequence    = seq;
            pkt->timeSeconds = static_cast<double>(seq) * 0.016;
            if (seq == 15u) {
                for (uint32_t i = entityCount; i < entityCount + 8u; ++i) {
                    CreateRenderEntity ent;
                    ent.id    = RenderEntityRef{scene, RenderEntityId{i, 1u}};
                    ent.world = MakeTranslation(static_cast<float>(i % 4u) * 1.5f - 2.25f, 1.5f, -7.f);
                    ent.mesh  = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
                    pkt->commands.push_back(std::move(ent));
                }
                entityCount += 8u;
            }
            for (uint32_t i = 0; i < entityCount; ++i) {
                const float x = static_cast<float>(i % 4u) * 1.5f - 2.25f + std::sin(static_cast<float>(seq) * 0.2f + static_cast<float>(i)) * 0.5f;
                const float y = (i >= 4u ? 1.5f : 0.f) + std::cos(static_cast<float>(seq) * 0.15f) * 0.25f;
                pkt->commands.push_back(SetRenderTransform{
                    .id       = RenderEntityRef{scene, RenderEntityId{i, 1u}},
                    .world    = MakeTranslation(x, y, -6.f),
                    .revision = seq,
                });
            }
            pkt->extensions.push_back(makeViewPayload());
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), seq));
            backend.ReclaimRetired();

            liveBufferHistory.push_back(backend.Mock().GetLiveResourceCounts().buffers);
            if (seq == 14u) {
                steadyBufferCreatesWindowA = backend.GpuOnlyStorageBufferCreateCount();
            } else if (seq == 26u) {
                steadyBufferCreatesWindowB = backend.GpuOnlyStorageBufferCreateCount();
            }
        }

        // Steady-state dynamic movement must stabilize buffer count with zero per-frame allocations.
        const uint32_t liveAt7  = liveBufferHistory[5];
        const uint32_t liveAt14 = liveBufferHistory[12];
        const uint32_t liveAt20 = liveBufferHistory[18];
        const uint32_t liveAt26 = liveBufferHistory[24];
        EXPECT_EQ(liveAt14, liveAt7);
        EXPECT_EQ(liveAt26, liveAt20);
        EXPECT_EQ(steadyBufferCreatesWindowA, 0u);
        EXPECT_EQ(steadyBufferCreatesWindowB, 0u);

        // Destroying view & scene must drop SceneGiRenderer's live persistent buffers cleanly.
        const uint32_t liveBeforeDestroy = backend.Mock().GetLiveResourceCounts().buffers;
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 27u;
            pkt->commands.push_back(DestroyView{view});
            pkt->commands.push_back(DestroyScene{scene});
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), 27u));
        }
        for (uint64_t seq = 28u; seq <= 30u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitOrchestratorSequence(*orchestrator, &backend.Mock(), seq));
            backend.ReclaimRetired();
        }
        EXPECT_LT(backend.Mock().GetLiveResourceCounts().buffers, liveBeforeDestroy);

        (void)mesh.UnsubscribeCpuGeometry();
        mesh = RenderMesh{};
        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        const auto liveAfterShutdown = backend.Mock().GetLiveResourceCounts();
        EXPECT_EQ(liveAfterShutdown.buffers, 0u);
        EXPECT_EQ(liveAfterShutdown.images, 0u);
        EXPECT_EQ(liveAfterShutdown.shaders, 0u);
    }

} // namespace sky::aurora::blind_test
