#include <gtest/gtest.h>

#include "FrameOrchestrator.h"
#include "graph/FrameGraphBuilder.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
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
#include <core/shapes/Base.h>
#include <core/shapes/TriangleMesh.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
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

        MeshGeometryData MakeBoxTriangleMesh(float minX, float maxX, float minY, float maxY, float minZ, float maxZ, uint32_t extraTris = 0)
        {
            std::vector<Vector3>  positions;
            std::vector<uint32_t> indices;
            positions.push_back(Vector3{minX, minY, minZ});
            positions.push_back(Vector3{maxX, minY, minZ});
            positions.push_back(Vector3{maxX, maxY, maxZ});
            indices.push_back(0u);
            indices.push_back(1u);
            indices.push_back(2u);

            for (uint32_t i = 0; i < extraTris; ++i) {
                const uint32_t base = static_cast<uint32_t>(positions.size());
                const float    t    = static_cast<float>(i + 1u) / static_cast<float>(extraTris + 2u);
                const float    mx   = minX + (maxX - minX) * t;
                positions.push_back(Vector3{minX, minY, maxZ});
                positions.push_back(Vector3{mx, maxY, minZ});
                positions.push_back(Vector3{maxX, minY, maxZ});
                indices.push_back(base + 0u);
                indices.push_back(base + 1u);
                indices.push_back(base + 2u);
            }

            MeshBuilder builder;
            builder.SetPositions(positions).SetIndices(indices).AddSubMesh(0u, static_cast<uint32_t>(indices.size()));
            auto built = builder.Build();
            EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
            return std::get<MeshGeometryData>(std::move(built));
        }

        DecodedTextureData MakeSolidTextureData(uint32_t width, uint32_t height, uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool bindless = false)
        {
            DecodedTextureData data;
            data.desc.imageType   = ImageType::IMAGE_2D;
            data.desc.format      = PixelFormat::RGBA8_UNORM;
            data.desc.extent      = Extent3D{width, height, 1u};
            data.desc.mipLevels   = 1u;
            data.desc.arrayLayers = 1u;
            data.desc.samples     = SampleCount::X1;
            data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;
            data.desc.memory      = MemoryType::GPU_ONLY;
            data.registerBindless = bindless;

            DecodedImageMip mip;
            mip.mipLevel   = 0u;
            mip.arrayLayer = 0u;
            mip.extent     = Extent3D{width, height, 1u};
            mip.rowPitch   = width * 4u;
            mip.bytes.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
            for (size_t i = 0; i < mip.bytes.size(); i += 4u) {
                mip.bytes[i + 0u] = r;
                mip.bytes[i + 1u] = g;
                mip.bytes[i + 2u] = b;
                mip.bytes[i + 3u] = a;
            }
            data.mips.push_back(std::move(mip));
            return data;
        }

        ShaderStageArtifactPtr MakeSealedMockArtifact(ShaderStageFlagBit stage, const std::string &entry, ShaderReflection reflection)
        {
            static constexpr std::array<uint8_t, 20> kDummySpirv = {
                0x03u, 0x02u, 0x23u, 0x07u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
                0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            };
            ShaderStageArtifact artifact;
            artifact.data.assign(kDummySpirv.begin(), kDummySpirv.end());
            artifact.identity.sourcePath  = "blind-test/mock-material.slang";
            artifact.identity.sourceEntry = entry;
            artifact.identity.nativeEntry = entry;
            artifact.identity.stage       = stage;
            artifact.identity.sourceHash  = Fnv1a64("blind-test/mock-material.slang");
            artifact.identity.variantHash = Fnv1a64("");
            artifact.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
            artifact.identity.producer    = {"blind-test-mock", "1", 1u, ShaderReflection::kProtocolVersion, 0u};

            reflection.kind         = ShaderReflectionKind::STAGE;
            reflection.stages       = stage;
            reflection.complete     = true;
            reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            reflection.nativeBindings.clear();
            for (const auto &res : reflection.resources) {
                reflection.nativeBindings.push_back(ShaderNativeBinding{
                    .set      = res.set,
                    .binding  = res.binding,
                    .stage    = stage,
                    .index    = res.binding,
                    .category = ShaderNativeCategory::DESCRIPTOR,
                    .space    = res.set,
                    .count    = res.count,
                });
            }
            artifact.reflection = std::move(reflection);

            std::string error;
            EXPECT_TRUE(SealShaderArtifact(artifact, error)) << error;
            return std::make_shared<const ShaderStageArtifact>(std::move(artifact));
        }

        // Builds a contract-validated Set-2 PBR material with roughness/metallic/baseColor and optional albedo texture.
        std::shared_ptr<const RenderMaterialData>
        MakeTestMaterialData(float defaultRoughness, const RenderResourceKey *albedoKey = nullptr)
        {
            ShaderReflection vsRefl;
            vsRefl.vertexInputs = {ShaderVertexInput{
                .semantic      = "POSITION",
                .semanticIndex = 0u,
                .location      = 0u,
                .scalarType    = ShaderScalarType::FLOAT,
                .components    = 3u,
            }};
            const auto vsArtifact = MakeSealedMockArtifact(ShaderStageFlagBit::VS, "VSMain", vsRefl);

            ShaderReflection fsRefl;
            ShaderBlockLayout matBlock;
            matBlock.name       = "gPbrMaterial";
            matBlock.structName = "PbrMaterialParams";
            matBlock.set        = 2u;
            matBlock.binding    = 0u;
            matBlock.size       = 32u;
            matBlock.alignment  = 16u;
            matBlock.members    = {
                ShaderBlockMember{
                    .name        = "roughness",
                    .offset      = 0u,
                    .size        = 4u,
                    .scalarType  = ShaderScalarType::FLOAT,
                    .kind        = ShaderTypeKind::SCALAR,
                    .rows        = 1u,
                    .cols        = 1u,
                    .alignment   = 4u,
                    .scalarBytes = 4u,
                },
                ShaderBlockMember{
                    .name        = "metallic",
                    .offset      = 4u,
                    .size        = 4u,
                    .scalarType  = ShaderScalarType::FLOAT,
                    .kind        = ShaderTypeKind::SCALAR,
                    .rows        = 1u,
                    .cols        = 1u,
                    .alignment   = 4u,
                    .scalarBytes = 4u,
                },
                ShaderBlockMember{
                    .name        = "baseColor",
                    .offset      = 16u,
                    .size        = 16u,
                    .scalarType  = ShaderScalarType::FLOAT,
                    .kind        = ShaderTypeKind::VECTOR,
                    .rows        = 1u,
                    .cols        = 4u,
                    .alignment   = 16u,
                    .scalarBytes = 4u,
                },
            };
            fsRefl.blocks.push_back(matBlock);
            fsRefl.declaredBlocks.push_back(matBlock);

            ShaderResource uboRes;
            uboRes.name             = "gPbrMaterial";
            uboRes.type             = ShaderResourceType::UNIFORM_BUFFER;
            uboRes.set              = 2u;
            uboRes.binding          = 0u;
            uboRes.count            = 1u;
            uboRes.stages           = ShaderStageFlagBit::FS;
            uboRes.declarationOwner = "blind-test/pbr";
            fsRefl.resources.push_back(uboRes);
            fsRefl.declarations.push_back(uboRes);

            if (albedoKey != nullptr) {
                ShaderResource texRes;
                texRes.name               = "gBaseColorMap";
                texRes.type               = ShaderResourceType::SAMPLED_IMAGE;
                texRes.set                = 2u;
                texRes.binding            = 1u;
                texRes.count              = 1u;
                texRes.texture.dimension  = ShaderTextureDimension::D2;
                texRes.texture.scalarType = ShaderScalarType::FLOAT;
                texRes.texture.components = 4u;
                texRes.stages             = ShaderStageFlagBit::FS;
                texRes.declarationOwner   = "blind-test/pbr";
                fsRefl.resources.push_back(texRes);
                fsRefl.declarations.push_back(texRes);

                ShaderResource smpRes;
                smpRes.name             = "gPbrSampler";
                smpRes.type             = ShaderResourceType::SAMPLER;
                smpRes.set              = 2u;
                smpRes.binding          = 5u;
                smpRes.count            = 1u;
                smpRes.sampler          = ShaderSamplerType::REGULAR;
                smpRes.stages           = ShaderStageFlagBit::FS;
                smpRes.declarationOwner = "blind-test/pbr";
                fsRefl.resources.push_back(smpRes);
                fsRefl.declarations.push_back(smpRes);
            }

            const auto fsArtifact = MakeSealedMockArtifact(ShaderStageFlagBit::FS, "FSMain", fsRefl);

            RenderTechniqueData program;
            program.backend  = API::VULKAN;
            program.vertex   = vsArtifact;
            program.fragment = fsArtifact;
            program.depth    = RasterDepthState{.test = true, .write = true, .compare = CompareOp::LESS_OR_EQUAL};
            program.cullMode = CullModeFlagBits::BACK;

            std::string error;
            EXPECT_TRUE(MergeShaderReflections(vsArtifact->reflection, program.reflection, error)) << error;
            EXPECT_TRUE(MergeShaderReflections(fsArtifact->reflection, program.reflection, error)) << error;
            program.reflection.vertexInputs = vsRefl.vertexInputs;

            auto matData = std::make_shared<RenderMaterialData>();
            EXPECT_TRUE(BuildMaterialSchema(program.reflection, program.variantSchema, matData->schema, error)) << error;

            ShaderParameterTable paramTable;
            EXPECT_TRUE(BuildShaderParameterTable(program.reflection, 1u, program.parameterAliases, paramTable, error)) << error;

            RenderMaterialTechnique tech;
            tech.tag            = Name("opaque");
            tech.program        = std::move(program);
            tech.parameters.set = 2u;
            tech.parameters.values.push_back(RenderMaterialValue{Name("roughness"), MakeShaderData<float>(defaultRoughness)});
            tech.parameters.values.push_back(RenderMaterialValue{Name("metallic"), MakeShaderData<float>(0.0f)});
            tech.parameters.values.push_back(RenderMaterialValue{Name("baseColor"), MakeShaderData<Vector4>(Vector4{0.8f, 0.7f, 0.6f, 1.f})});
            if (albedoKey != nullptr) {
                tech.parameters.images.push_back(RenderMaterialImage{Name("gBaseColorMap"), *albedoKey});
                tech.parameters.samplers.push_back(RenderMaterialSampler{Name("gPbrSampler"), Sampler::Descriptor{}});
            }

            MaterialOverrideInput defaults;
            for (const auto &val : tech.parameters.values) {
                defaults.fields.emplace_back(val.name, val.value);
            }
            const auto packed = MaterialBinder::PackDefaultBlob(matData->schema.set2Layout, defaults);
            EXPECT_TRUE(std::holds_alternative<MaterialParamBlob>(packed));

            matData->techniques.push_back(std::move(tech));
            return matData;
        }

        // Wraps an IFrameContext to deterministically gate TryCollect (actively encoding) and inspect compiled graphs.
        class GatedFrameContext final : public IFrameContext {
        public:
            struct GateState {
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

            explicit GatedFrameContext(std::unique_ptr<IFrameContext> innerCtx) : inner(std::move(innerCtx)) {}

            std::shared_ptr<GateState> GetGateState() const noexcept { return gateState; }

            void HoldNextDispatch(uint32_t dispatchOrdinal)
            {
                std::lock_guard lock(gateState->mutex);
                gateState->holdDispatchOrdinal = dispatchOrdinal;
                gateState->heldReleased        = false;
            }

            bool WaitUntilHeld(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
            {
                std::unique_lock lock(gateState->mutex);
                return gateState->cv.wait_for(lock, timeout, [&]() { return gateState->heldReached; });
            }

            void ReleaseHeldEncode() { gateState->Release(); }

            uint64_t LastSubmittedSerial() const noexcept
            {
                return lastSubmittedSerial.load(std::memory_order_acquire);
            }

            uint32_t DispatchCount() const noexcept
            {
                return dispatchCount.load(std::memory_order_acquire);
            }

            std::shared_ptr<const FrozenFrameGraph> LastCompiledGraph() const
            {
                std::lock_guard lock(stateMutex);
                return lastCompiledGraph;
            }

            BeginBackendSlotResult BeginSlot() noexcept override { return inner->BeginSlot(); }

            std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept override
            {
                return inner->AllocateFrameUpload(slot, size, alignment);
            }

            FrameCompileResult Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override
            {
                {
                    std::lock_guard lock(stateMutex);
                    lastCompiledGraph = graph;
                }
                return inner->Compile(slot, std::move(graph));
            }

            FrameDispatchResult Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool) noexcept override
            {
                auto res = inner->Dispatch(compiled, workerPool);
                if (const auto *ticket = std::get_if<EncodingTicket>(&res)) {
                    const uint32_t ordinal = dispatchCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    std::lock_guard lock(gateState->mutex);
                    if (gateState->holdDispatchOrdinal != 0u && ordinal == gateState->holdDispatchOrdinal) {
                        gateState->heldSessionId = ticket->sessionId;
                        gateState->heldReached   = true;
                        gateState->cv.notify_all();
                    }
                }
                return res;
            }

            FrameCollectResult TryCollect(const EncodingTicket &ticket) noexcept override
            {
                {
                    std::lock_guard lock(gateState->mutex);
                    if (gateState->heldSessionId != 0u && ticket.sessionId == gateState->heldSessionId && !gateState->heldReleased) {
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
                auto res = inner->Submit(recorded, presents, readbacks);
                if (const auto *accepted = std::get_if<SubmissionAccepted>(&res)) {
                    lastSubmittedSerial.store(accepted->token.serial, std::memory_order_release);
                }
                return res;
            }

            FrameOperationResult Discard(BackendFrameSlot slot) noexcept override { return inner->Discard(slot); }

            size_t                         PollCompleted(std::span<FrameCompletion> destination) noexcept override { return inner->PollCompleted(destination); }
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
                {
                    std::lock_guard lock(stateMutex);
                    notifyCallback = callback;
                }
                inner->SetCompletionNotify(std::move(callback));
            }

            void FireCompletionNotify()
            {
                std::function<void()> cb;
                {
                    std::lock_guard lock(stateMutex);
                    cb = notifyCallback;
                }
                if (cb) {
                    cb();
                }
            }

            bool SetGpuProfilingEnabled(bool enabled) noexcept override { return inner->SetGpuProfilingEnabled(enabled); }
            bool IsGpuProfilingEnabled() const noexcept override { return inner->IsGpuProfilingEnabled(); }
            void WaitIdle() noexcept override { inner->WaitIdle(); }

        private:
            std::unique_ptr<IFrameContext>          inner;
            std::shared_ptr<GateState>              gateState = std::make_shared<GateState>();
            mutable std::mutex                      stateMutex;
            std::shared_ptr<const FrozenFrameGraph> lastCompiledGraph;
            std::function<void()>                   notifyCallback;
            std::atomic<uint32_t>                   dispatchCount{0};
            std::atomic<uint64_t>                   lastSubmittedSerial{0};
        };

        // Wraps MockRenderBackend through IRenderBackend for upload gating, failure injection, and handle audits.
        class InterceptingBackend final : public IRenderBackend {
        public:
            explicit InterceptingBackend(MockRenderBackendConfig config = {}) : inner(std::move(config)) {}

            MockRenderBackend &Mock() noexcept { return inner; }
            const MockRenderBackend &Mock() const noexcept { return inner; }

            GatedFrameContext *LastContext() const noexcept
            {
                std::lock_guard lock(mutex);
                return lastContext;
            }

            void SetDeferUploads(bool defer)
            {
                std::lock_guard lock(mutex);
                deferUploads = defer;
            }

            void ReleaseDeferredUploads()
            {
                std::vector<std::function<void()>> listeners;
                {
                    std::lock_guard lock(mutex);
                    deferUploads = false;
                    deferredUploadValues.clear();
                    listeners.reserve(uploadListeners.size());
                    for (const auto &[id, cb] : uploadListeners) {
                        if (cb) {
                            listeners.push_back(cb);
                        }
                    }
                }
                for (const auto &cb : listeners) {
                    cb();
                }
            }

            void FailNextWriteHostBuffer(uint32_t count = 1u)
            {
                std::lock_guard lock(mutex);
                failWriteHostBufferRemaining = count;
            }

            void FailNextUploadQueryAsFailed(uint32_t count = 1u)
            {
                std::lock_guard lock(mutex);
                failUploadQueryRemaining = count;
            }

            bool WasImageDestroyed(ImageHandle handle) const
            {
                std::lock_guard lock(mutex);
                return destroyedImages.contains(handle);
            }

            uint32_t EnqueueRetireCount() const noexcept
            {
                return enqueueRetireCount.load(std::memory_order_acquire);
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
                return inner.CreateBuffer(desc);
            }
            FrameOperationResult DestroyBuffer(BufferHandle handle) noexcept override { return inner.DestroyBuffer(handle); }

            FrameOperationResult WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept override
            {
                {
                    std::lock_guard lock(mutex);
                    if (failWriteHostBufferRemaining > 0u) {
                        --failWriteHostBufferRemaining;
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Injected WriteHostBuffer failure"};
                    }
                }
                return inner.WriteHostBuffer(handle, offset, data);
            }

            std::variant<FrameError, ImageHandle> CreateImage(const BackendImageDesc &desc) noexcept override { return inner.CreateImage(desc); }

            FrameOperationResult DestroyImage(ImageHandle handle) noexcept override
            {
                const auto res = inner.DestroyImage(handle);
                if (std::holds_alternative<FrameOperationComplete>(res)) {
                    std::lock_guard lock(mutex);
                    destroyedImages.insert(handle);
                }
                return res;
            }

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
                auto  wrapped = std::make_unique<GatedFrameContext>(std::move(std::get<std::unique_ptr<IFrameContext>>(res)));
                auto *raw     = wrapped.get();
                {
                    std::lock_guard lock(mutex);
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
                    if (failUploadQueryRemaining > 0u) {
                        --failUploadQueryRemaining;
                        failedUploadValues.insert(sp->value);
                    } else if (deferUploads) {
                        deferredUploadValues.insert(sp->value);
                    }
                }
                return res;
            }

            UploadStatus QueryUpload(SyncPoint point) const noexcept override
            {
                {
                    std::lock_guard lock(mutex);
                    if (failedUploadValues.contains(point.value)) {
                        return UploadStatus::FAILED;
                    }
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
                std::lock_guard lock(mutex);
                uploadListeners[id] = std::move(callback);
                return id;
            }

            void RemoveUploadCompletionListener(uint64_t listenerId) noexcept override
            {
                {
                    std::lock_guard lock(mutex);
                    uploadListeners.erase(listenerId);
                }
                inner.RemoveUploadCompletionListener(listenerId);
            }

            RetireSet CaptureRetireSet() const noexcept override { return inner.CaptureRetireSet(); }
            bool      IsRetired(const RetireSet &retireSet) const noexcept override { return inner.IsRetired(retireSet); }
            bool      IsPointCompleted(SyncPoint point) const noexcept override { return inner.IsPointCompleted(point); }

            void EnqueueRetire(RetireSet retireSet, std::function<void()> releaser) override
            {
                enqueueRetireCount.fetch_add(1u, std::memory_order_relaxed);
                inner.EnqueueRetire(std::move(retireSet), std::move(releaser));
            }

            size_t ReclaimRetired() noexcept override { return inner.ReclaimRetired(); }

            bool SetTransientAliasingMode(TransientAliasingMode mode) noexcept override { return inner.SetTransientAliasingMode(mode); }
            TransientAliasingMode GetTransientAliasingMode() const noexcept override { return inner.GetTransientAliasingMode(); }
            void WaitIdle() noexcept override { inner.WaitIdle(); }

        private:
            MockRenderBackend       inner;
            mutable std::mutex      mutex;
            GatedFrameContext      *lastContext                  = nullptr;
            bool                    deferUploads                 = false;
            uint32_t                failWriteHostBufferRemaining = 0u;
            uint32_t                failUploadQueryRemaining     = 0u;
            std::set<uint64_t>      deferredUploadValues;
            std::set<uint64_t>      failedUploadValues;
            std::set<ImageHandle>                  destroyedImages;
            std::map<uint64_t, std::function<void()>> uploadListeners;
            std::atomic<uint32_t>                  enqueueRetireCount{0};
        };

        struct ProbeObservation {
            uint64_t                          sequence = 0u;
            std::optional<ResolvedMaterialBinding> materialBinding;
            std::optional<ResolvedMeshDraw>   meshDraw;
            std::vector<PreparedDrawItem>     preparedDraws;
            std::vector<PreparedObjectData>   preparedObjects;
            std::vector<PreparedDrawPacket>   sceneGeometryPackets;
            bool                              hadSceneGeometryResolver = false;
            std::vector<ResolvedSceneGeometry> resolvedGeometry;
            ImageHandle                       resolvedTextureImage;
            Extent3D                          resolvedTextureExtent{};
            BufferHandle                      resolvedParamBufferHandle;
            uint32_t                          resolvedParamOffset = 0u;
            uint32_t                          resolvedParamSize   = 0u;
            float                             observedParamRoughness = -1.f;
            BufferHandle                      resolvedVertexBufferHandle;
            uint64_t                          resolvedVertexOffset = 0u;
        };

        // Coordinator-side observer feature recording Compose-time bindings, bounds, and lazy GI resolver calls.
        class RrmProbeFeature final : public IFrameGraphFeature {
        public:
            struct Config {
                ViewportId                viewport;
                MaterialInstanceResHandle probeMaterial;
                MeshResHandle             probeMesh;
                bool                      callResolveSceneGeometry      = false;
                bool                      callResolveSceneGeometryTwice = false;
                bool                      emitClearPass                 = true;
            };

            explicit RrmProbeFeature(MockRenderBackend &mockRef) : mock(mockRef) {}

            void SetConfig(Config next)
            {
                std::lock_guard lock(mutex);
                config = next;
            }

            std::vector<ProbeObservation> TakeObservations()
            {
                std::lock_guard lock(mutex);
                auto            out = std::move(observations);
                observations.clear();
                return out;
            }

            Name GetName() const override { return Name("blind.rrm.probe"); }

            FrameOperationResult BuildView(FrameGraphBuildContext &context, const PreparedViewData &view) override
            {
                Config cfg;
                {
                    std::lock_guard lock(mutex);
                    cfg = config;
                }
                ProbeObservation obs;
                obs.sequence                 = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;
                obs.preparedDraws            = view.preparedDraws;
                obs.preparedObjects          = view.preparedObjects;
                obs.sceneGeometryPackets     = view.sceneGeometry;
                obs.hadSceneGeometryResolver = context.GetInputs().sceneGeometry != nullptr;

                if (cfg.callResolveSceneGeometry && context.GetInputs().sceneGeometry && !view.sceneGeometry.empty()) {
                    const auto res = context.GetInputs().sceneGeometry->Resolve(view.sceneGeometry);
                    if (const auto *resolved = std::get_if<std::vector<ResolvedSceneGeometry>>(&res)) {
                        obs.resolvedGeometry = *resolved;
                    }
                    if (cfg.callResolveSceneGeometryTwice) {
                        const auto res2 = context.GetInputs().sceneGeometry->Resolve(view.sceneGeometry);
                        if (const auto *resolved2 = std::get_if<std::vector<ResolvedSceneGeometry>>(&res2)) {
                            EXPECT_EQ(resolved2->size(), obs.resolvedGeometry.size());
                            for (size_t i = 0; i < std::min(resolved2->size(), obs.resolvedGeometry.size()); ++i) {
                                EXPECT_EQ((*resolved2)[i].geometry.get(), obs.resolvedGeometry[i].geometry.get());
                            }
                        }
                    }
                }

                std::lock_guard lock(mutex);
                pendingViewObs = std::move(obs);
                return FrameOperationComplete{};
            }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &) override
            {
                Config           cfg;
                ProbeObservation obs;
                {
                    std::lock_guard lock(mutex);
                    cfg = config;
                    if (pendingViewObs) {
                        obs = std::move(*pendingViewObs);
                        pendingViewObs.reset();
                    } else {
                        obs.sequence                 = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;
                        obs.hadSceneGeometryResolver = context.GetInputs().sceneGeometry != nullptr;
                    }
                }

                if (cfg.probeMaterial.IsValid()) {
                    const auto resolved = context.ResolveMaterialBinding(cfg.probeMaterial, Name("opaque"), 1u, false);
                    if (const auto *mat = std::get_if<ResolvedMaterialBinding>(&resolved)) {
                        obs.materialBinding     = *mat;
                        obs.resolvedParamOffset = mat->paramOffset;
                        obs.resolvedParamSize   = mat->paramSize;
                        if (!mat->textures.empty()) {
                            const auto imgDesc = context.GetImageDescriptor(mat->textures.front().second);
                            if (imgDesc) {
                                obs.resolvedTextureExtent = imgDesc->extent;
                            }
                        }
                    }
                }

                if (cfg.probeMesh.IsValid() && obs.materialBinding && obs.materialBinding->shader.IsValid()) {
                    const auto meshRes = context.ResolveMeshDraw(cfg.probeMesh, 0u, 0u, obs.materialBinding->shader, 1u);
                    if (const auto *mesh = std::get_if<ResolvedMeshDraw>(&meshRes)) {
                        obs.meshDraw = *mesh;
                        if (!mesh->vertices.empty()) {
                            obs.resolvedVertexOffset = mesh->vertices.front().range.offset;
                        }
                    }
                }

                if (cfg.emitClearPass && cfg.viewport.IsValid()) {
                    if (const auto out = context.GetOutput(cfg.viewport)) {
                        ClearImagePass clear;
                        clear.image        = out->color;
                        clear.color        = ClearValue(0.1f, 0.2f, 0.3f, 1.0f);
                        clear.sideEffect   = true;
                        clear.profileLabel = "rrm_probe_clear";
                        (void)context.ClearImage(std::move(clear));
                        (void)context.Export(out->color);
                    }
                }

                {
                    std::lock_guard lock(mutex);
                    observations.push_back(std::move(obs));
                }
                return FrameOperationComplete{};
            }

            // Enriches the latest observation with native handles inspected from the compiled FrozenFrameGraph.
            void EnrichFromGraph(const std::shared_ptr<const FrozenFrameGraph> &graph)
            {
                if (!graph) {
                    return;
                }
                std::lock_guard lock(mutex);
                if (observations.empty()) {
                    return;
                }
                auto &obs = observations.back();
                const auto &data = graph->GetData();
                if (obs.materialBinding) {
                    const auto paramIdx = obs.materialBinding->paramBuffer.index;
                    if (paramIdx < data.buffers.size()) {
                        obs.resolvedParamBufferHandle = data.buffers[paramIdx].buffer;
                        const auto bytesRes           = mock.ReadMockBuffer(obs.resolvedParamBufferHandle);
                        if (const auto *bytes = std::get_if<std::vector<uint8_t>>(&bytesRes)) {
                            if (obs.resolvedParamOffset + sizeof(float) <= bytes->size()) {
                                std::memcpy(&obs.observedParamRoughness, bytes->data() + obs.resolvedParamOffset, sizeof(float));
                            }
                        }
                    }
                    if (!obs.materialBinding->textures.empty()) {
                        const auto imgIdx = obs.materialBinding->textures.front().second.index;
                        if (imgIdx < data.images.size()) {
                            obs.resolvedTextureImage = data.images[imgIdx].image;
                        }
                    }
                }
                if (obs.meshDraw && !obs.meshDraw->vertices.empty()) {
                    const auto vbIdx = obs.meshDraw->vertices.front().range.buffer.index;
                    if (vbIdx < data.buffers.size()) {
                        obs.resolvedVertexBufferHandle = data.buffers[vbIdx].buffer;
                    }
                }
            }

        private:
            MockRenderBackend              &mock;
            mutable std::mutex              mutex;
            Config                          config;
            std::optional<ProbeObservation> pendingViewObs;
            std::vector<ProbeObservation>   observations;
        };

        bool WaitForSequenceCompletion(FrameOrchestrator &orchestrator,
                                       InterceptingBackend &backend,
                                       uint64_t targetSequence,
                                       bool autoCompleteGpu = true,
                                       std::chrono::milliseconds timeout = std::chrono::milliseconds(4000))
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            std::array<RendererEvent, 32> events;
            while (std::chrono::steady_clock::now() < deadline) {
                if (autoCompleteGpu) {
                    if (auto *ctx = backend.LastContext()) {
                        const uint64_t submitted = ctx->LastSubmittedSerial();
                        if (submitted > 0u) {
                            backend.Mock().CompleteUpTo(submitted);
                            ctx->FireCompletionNotify();
                        }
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

        bool WaitForPacketApplied(FrameOrchestrator &orchestrator,
                                  uint64_t targetSequence,
                                  std::chrono::milliseconds timeout = std::chrono::milliseconds(4000))
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            std::array<RendererEvent, 32> events;
            while (std::chrono::steady_clock::now() < deadline) {
                const size_t n = orchestrator.PollEvents(events);
                for (size_t i = 0; i < n; ++i) {
                    if (const auto *applied = std::get_if<PacketApplied>(&events[i])) {
                        if (applied->sequence >= targetSequence) {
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

        bool WaitForPacketFailure(FrameOrchestrator        &orchestrator,
                                  uint64_t                  targetSequence,
                                  std::chrono::milliseconds timeout = std::chrono::milliseconds(4000))
        {
            const auto                    deadline = std::chrono::steady_clock::now() + timeout;
            std::array<RendererEvent, 32> events;
            while (std::chrono::steady_clock::now() < deadline) {
                const size_t n = orchestrator.PollEvents(events);
                for (size_t i = 0; i < n; ++i) {
                    if (const auto *fail = std::get_if<RendererFailure>(&events[i])) {
                        if (fail->packetSequence == targetSequence) {
                            return true;
                        }
                    }
                    if (const auto *applied = std::get_if<PacketApplied>(&events[i])) {
                        if (applied->sequence == targetSequence) {
                            ADD_FAILURE() << "Unexpected PacketApplied on failing seq=" << targetSequence;
                            return false;
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return false;
        }

        // Ensures a held encode gate is released even if an ASSERT exits early or GatedFrameContext is already destroyed.
        struct ScopedReleaseEncode final {
            std::shared_ptr<GatedFrameContext::GateState> gate;

            explicit ScopedReleaseEncode(GatedFrameContext *ctx) : gate(ctx ? ctx->GetGateState() : nullptr) {}

            ~ScopedReleaseEncode()
            {
                if (gate) {
                    gate->Release();
                }
            }
        };

        FrameExtensionPayload MakeProbePayload(Name feature, ViewportId vp, bool requireSceneGeometry = false)
        {
            FrameExtensionPayload payload;
            payload.feature              = feature;
            payload.outputs              = {vp};
            payload.requireSceneGeometry = requireSceneGeometry;
            return payload;
        }

        std::shared_ptr<const FrozenFrameGraph> MakeEmptyClearGraph(MockRenderBackend &mock, ImageHandle img, const Image::Descriptor &desc)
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
            clear.color      = ClearValue(0.25f, 0.5f, 0.75f, 1.0f);
            clear.sideEffect = true;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.ClearImage(clear)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(h)));
            auto frozen = builder.Freeze();
            EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
            return std::get<std::shared_ptr<const FrozenFrameGraph>>(std::move(frozen));
        }

    } // namespace

    // -------------------------------------------------------------------------
    // 1. Compose-time ResourceLastUse contract & multi-timeline gating
    // -------------------------------------------------------------------------

    TEST(ResourceLastUseContract, RecordMonotonicMultiTimelineAndToRetireSet)
    {
        ResourceLastUse lastUse;
        EXPECT_TRUE(lastUse.Empty());

        lastUse.Record(INVALID_TIMELINE_ID, 42u);
        lastUse.Record(1u, 0u);
        EXPECT_TRUE(lastUse.Empty());

        lastUse.Record(1u, 10u);
        lastUse.Record(1u, 5u);
        lastUse.Record(1u, 15u);
        EXPECT_EQ(lastUse.points.size(), 1u);
        EXPECT_EQ(lastUse.points[0], (SyncPoint{1u, 15u}));

        // Spill past SmallVector inline capacity of 4 timelines.
        for (TimelineId t = 2u; t <= 6u; ++t) {
            lastUse.Record(t, static_cast<uint64_t>(t) * 10u);
        }
        EXPECT_EQ(lastUse.points.size(), 6u);

        const ResourceLastUse copied(lastUse);
        EXPECT_EQ(copied.points.size(), 6u);
        const RetireSet retire = copied.ToRetireSet();
        EXPECT_EQ(retire.points.size(), 6u);

        lastUse.Clear();
        EXPECT_TRUE(lastUse.Empty());
        EXPECT_EQ(copied.points.size(), 6u);
    }

    TEST(ResourceLastUseContract, MultiContextIndependentTimelinesAndDiscardGateIsRetired)
    {
        MockRenderBackendConfig cfg;
        cfg.autoCompleteOnSubmit = false;
        MockRenderBackend backend(cfg);

        auto ctxARes = backend.CreateFrameContext();
        auto ctxBRes = backend.CreateFrameContext();
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxARes));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxBRes));
        auto ctxA = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxARes));
        auto ctxB = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxBRes));

        EXPECT_NE(ctxA->GetTimelineId(), ctxB->GetTimelineId());
        EXPECT_NE(ctxA->GetTimelineId(), backend.GetUploadTimelineId());

        BackendImageDesc imgDesc;
        imgDesc.format = PixelFormat::RGBA8_UNORM;
        imgDesc.extent = Extent3D{8u, 8u, 1u};
        imgDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
        auto imgARes   = backend.CreateImage(imgDesc);
        auto imgBRes   = backend.CreateImage(imgDesc);
        ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgARes));
        ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgBRes));
        const ImageHandle imgA = std::get<ImageHandle>(imgARes);
        const ImageHandle imgB = std::get<ImageHandle>(imgBRes);

        Image::Descriptor fgDesc;
        fgDesc.format = imgDesc.format;
        fgDesc.extent = imgDesc.extent;
        fgDesc.usage  = imgDesc.usage;

        const auto slotARes = ctxA->BeginSlot();
        const auto slotBRes = ctxB->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotARes));
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotBRes));
        const BackendFrameSlot slotA = std::get<BackendFrameSlot>(slotARes);
        const BackendFrameSlot slotB = std::get<BackendFrameSlot>(slotBRes);

        ResourceLastUse sharedLastUse;
        sharedLastUse.Record(ctxA->GetTimelineId(), ctxA->ExpectedValue(slotA));
        sharedLastUse.Record(ctxB->GetTimelineId(), ctxB->ExpectedValue(slotB));

        // Still encoding on both A and B (not yet submitted): must not be retired.
        EXPECT_FALSE(backend.IsRetired(sharedLastUse.ToRetireSet()));

        // Independent upload completing must NOT advance graphics timelines.
        BackendBufferDesc bufDesc;
        bufDesc.size   = 64u;
        bufDesc.usage  = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        auto bufRes    = backend.CreateBuffer(bufDesc);
        ASSERT_TRUE(std::holds_alternative<BufferHandle>(bufRes));
        const BufferHandle uploadDst = std::get<BufferHandle>(bufRes);

        auto stagingRes = backend.AcquireUploadStaging(64u, 16u);
        ASSERT_TRUE(std::holds_alternative<UploadStaging>(stagingRes));
        const UploadStaging staging = std::get<UploadStaging>(stagingRes);
        std::memset(staging.cpuPtr, 0x5Au, 64u);
        UploadCommand cmd;
        cmd.kind         = UploadCommandKind::BUFFER;
        cmd.stagingToken = staging.token;
        cmd.byteSize     = 64u;
        cmd.dstBuffer    = uploadDst;
        const auto upRes = backend.SubmitUploads(std::span{&cmd, 1u}, QueueClass::TRANSFER);
        ASSERT_TRUE(std::holds_alternative<SyncPoint>(upRes));
        EXPECT_FALSE(backend.IsRetired(sharedLastUse.ToRetireSet()));

        // Submit A; discard B (discarded slot must advance B's completed value without deadlocking).
        auto compiledA = ctxA->Compile(slotA, MakeEmptyClearGraph(backend, imgA, fgDesc));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiledA));
        auto dispA = ctxA->Dispatch(std::get<std::unique_ptr<BackendCompiledFrame>>(compiledA));
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispA));
        FrameCollectResult colA = FramePending{};
        for (int attempt = 0; attempt < 200; ++attempt) {
            colA = ctxA->TryCollect(std::get<EncodingTicket>(dispA));
            if (!std::holds_alternative<FramePending>(colA)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(colA));
        auto subA = ctxA->Submit(std::get<std::unique_ptr<RecordedFrame>>(colA));
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(subA));

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctxB->Discard(slotB)));
        // B discarded, so B's point is complete, but A is still in flight on GPU.
        EXPECT_TRUE(backend.IsPointCompleted(SyncPoint{ctxB->GetTimelineId(), ctxB->ExpectedValue(slotB)}));
        EXPECT_FALSE(backend.IsRetired(sharedLastUse.ToRetireSet()));

        // Once A finishes on GPU, combined ResourceLastUse retires cleanly.
        backend.CompleteUpTo(std::get<SubmissionAccepted>(subA).token.serial);
        std::array<FrameCompletion, 4> done{};
        (void)ctxA->PollCompleted(done);
        EXPECT_TRUE(backend.IsRetired(sharedLastUse.ToRetireSet()));

        ctxA->WaitIdle();
        ctxB->WaitIdle();
        ctxA.reset();
        ctxB.reset();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(imgA)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(imgB)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(uploadDst)));
        backend.ReclaimRetired();
        const auto live = backend.GetLiveResourceCounts();
        EXPECT_EQ(live.buffers, 0u);
        EXPECT_EQ(live.images, 0u);
    }

    TEST(ResourceLastUseRrm, ActivelyEncodingFramePreventsTextureDestroyUntilTimelineCompletes)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        FrameOrchestratorInit init;
        init.inflightFrames                        = 3u;
        init.maxInflightEncodes                    = 2u;
        init.maxPendingPackets                     = 4u;
        init.resourceBudget.maxUploadBytesPerFrame = 1024u * 1024u;

        auto orchRes = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        ASSERT_NE(host, nullptr);

        auto probe = std::make_shared<RrmProbeFeature>(backend.Mock());
        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        const Uuid texAKey = Uuid::Create();
        auto       texA    = host->CreateTextureWithMetadata(MakeSolidTextureData(32u, 32u, 255u, 0u, 0u, 255u), texAKey, 1u, 1u);
        const RenderResourceKey texAResKey{texAKey, 1u, 1u};
        auto matA     = host->CreateMaterialWithData(MakeTestMaterialData(0.3f, &texAResKey), Uuid::Create(), 1u, 1u);
        auto instA    = matA.GetDefaultInstance();
        ASSERT_TRUE(texA.IsValid());
        ASSERT_TRUE(instA.IsValid());

        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = instA.GetHandle()});

        // Frame 1: bootstrap viewport + feature and upload texA to residency.
        {
            auto pkt = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Frame 2: confirm texA is resident and capture its native ImageHandle.
        ImageHandle texAHandle;
        for (uint64_t seq = 2u; seq <= 3u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().resolvedTextureExtent.width == 32u) {
                texAHandle = obs.back().resolvedTextureImage;
                break;
            }
        }
        ASSERT_TRUE(texAHandle.IsValid());

        // Arm encode gate on the next dispatch so Frame 4 stays actively encoding (NOT yet submitted).
        auto *gatedCtx = backend.LastContext();
        ASSERT_NE(gatedCtx, nullptr);
        const uint32_t nextOrdinal = gatedCtx->DispatchCount() + 1u;
        gatedCtx->HoldNextDispatch(nextOrdinal);
        ScopedReleaseEncode releaseGuard{gatedCtx};

        // Frame 4: uses instA/texA during Compose, then pauses inside actively encoding state.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 4u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(gatedCtx->WaitUntilHeld());
        }

        // Release texA (refCount -> 0) and create texB while Frame 4 encodes.
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = MaterialInstanceResHandle{}});
        instA = RenderMaterialInstance{};
        matA  = RenderMaterial{};
        texA  = RenderTexture{};
        auto texB = host->CreateTextureWithMetadata(MakeSolidTextureData(32u, 32u, 0u, 255u, 0u, 255u), Uuid::Create(), 1u, 1u);
        ASSERT_TRUE(texB.IsValid());

        // Frame 5 applies Release(texA) and uploads texB while Frame 4 is STILL encoding.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 5u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForPacketApplied(*orchestrator, 5u));
        }

        // Frame 4 stamped ResourceLastUse during Compose; texA MUST NOT be destroyed yet.
        EXPECT_FALSE(backend.WasImageDestroyed(texAHandle));
        EXPECT_TRUE(backend.GetImageDesc(texAHandle).has_value());

        // Release Frame 4 encode gate and complete Frames 4 & 5 on GPU.
        gatedCtx->ReleaseHeldEncode();
        ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 5u, true));

        // Frame 6 triggers boundary reclamation now that Frame 4's timeline is complete.
        for (uint64_t seq = 6u; seq <= 8u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            backend.ReclaimRetired();
            if (backend.WasImageDestroyed(texAHandle)) {
                break;
            }
        }
        EXPECT_TRUE(backend.WasImageDestroyed(texAHandle));
        EXPECT_FALSE(backend.GetImageDesc(texAHandle).has_value());

        texB = RenderTexture{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        const auto live = backend.Mock().GetLiveResourceCounts();
        EXPECT_EQ(live.buffers, 0u);
        EXPECT_EQ(live.images, 0u);
        EXPECT_EQ(live.shaders, 0u);
    }

    TEST(ResourceLastUseRrm, MaterialInstanceOverrideWhileEncodingAllocatesCowSliceThenWritesInPlaceAfterComplete)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        FrameOrchestratorInit init;
        init.inflightFrames     = 3u;
        init.maxInflightEncodes = 2u;
        init.maxPendingPackets  = 4u;

        auto orchRes = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.25f), Uuid::Create(), 1u, 1u);
        auto inst = mat.CreateInstance();
        ASSERT_TRUE(inst.IsValid());
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle()});

        // Frame 1: create material & verify baseline slice contains 0.25f.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obs1 = probe->TakeObservations();
        ASSERT_FALSE(obs1.empty());
        ASSERT_TRUE(obs1.back().resolvedParamBufferHandle.IsValid());
        EXPECT_NEAR(obs1.back().observedParamRoughness, 0.25f, 1e-4f);

        // Hold Frame 2 actively encoding (Compose done, Submit NOT called yet).
        auto          *gatedCtx    = backend.LastContext();
        ASSERT_NE(gatedCtx, nullptr);
        const uint32_t nextOrdinal = gatedCtx->DispatchCount() + 1u;
        gatedCtx->HoldNextDispatch(nextOrdinal);
        ScopedReleaseEncode releaseGuard{gatedCtx};

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 2u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(gatedCtx->WaitUntilHeld());
        }
        probe->EnrichFromGraph(gatedCtx->LastCompiledGraph());
        const auto obs2 = probe->TakeObservations();
        ASSERT_FALSE(obs2.empty());
        const BufferHandle frame2Buf    = obs2.back().resolvedParamBufferHandle;
        const uint32_t     frame2Offset = obs2.back().resolvedParamOffset;
        ASSERT_TRUE(frame2Buf.IsValid());

        // Mutate material override while Frame 2 is actively encoding -> ApplyResourceOps(3) allocates a COW slice.
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.75f)));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 3u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForPacketApplied(*orchestrator, 3u));
        }

        // Read Frame 2's slice directly while Frame 2 is STILL actively encoding: MUST still be 0.25f (uncorrupted!).
        const auto frame2BytesRes = backend.Mock().ReadMockBuffer(frame2Buf);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(frame2BytesRes));
        float frame2RoughnessNow = -1.f;
        std::memcpy(&frame2RoughnessNow, std::get<std::vector<uint8_t>>(frame2BytesRes).data() + frame2Offset, sizeof(float));
        EXPECT_NEAR(frame2RoughnessNow, 0.25f, 1e-4f);

        // Release Frame 2 and complete Frames 2 & 3; verify Frame 3/4 uses a distinct COW slice with 0.75f.
        gatedCtx->ReleaseHeldEncode();
        ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 3u, true));

        // Probe Frame 4 without mutation to confirm steady slice address after Frame 3 completes.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 4u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 4u, true));
        }
        probe->EnrichFromGraph(gatedCtx->LastCompiledGraph());
        const auto obs4 = probe->TakeObservations();
        ASSERT_FALSE(obs4.empty());
        const BufferHandle frame3Buf    = obs4.back().resolvedParamBufferHandle;
        const uint32_t     frame3Offset = obs4.back().resolvedParamOffset;
        EXPECT_TRUE(frame3Buf != frame2Buf || frame3Offset != frame2Offset);
        EXPECT_NEAR(obs4.back().observedParamRoughness, 0.75f, 1e-4f);

        // With no frames in flight referencing inst, Frame 5 override MUST write in-place on (frame3Buf, frame3Offset).
        backend.ReclaimRetired();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.90f)));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 5u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 5u, true));
        }
        probe->EnrichFromGraph(gatedCtx->LastCompiledGraph());
        const auto obs5 = probe->TakeObservations();
        ASSERT_FALSE(obs5.empty());
        EXPECT_EQ(obs5.back().resolvedParamBufferHandle, frame3Buf);
        EXPECT_EQ(obs5.back().resolvedParamOffset, frame3Offset);
        EXPECT_NEAR(obs5.back().observedParamRoughness, 0.90f, 1e-4f);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        const auto live = backend.Mock().GetLiveResourceCounts();
        EXPECT_EQ(live.buffers, 0u);
        EXPECT_EQ(live.images, 0u);
        EXPECT_EQ(live.shaders, 0u);
    }

    TEST(ResourceLastUseRrm, ActivelyEncodingFramePreventsGeometryPoolReuseUntilComplete)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        FrameOrchestratorInit init;
        init.inflightFrames     = 3u;
        init.maxInflightEncodes = 2u;
        init.maxPendingPackets  = 4u;

        auto orchRes = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mat   = host->CreateMaterialWithData(MakeTestMaterialData(0.5f), Uuid::Create(), 1u, 1u);
        auto inst  = mat.GetDefaultInstance();
        auto meshA = host->CreateMesh(MakeBoxTriangleMesh(-1.f, 1.f, -1.f, 1.f, -1.f, 1.f, 4u), Uuid::Create(), 1u);

        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle(), .probeMesh = meshA.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        BufferHandle meshAVb;
        uint64_t     meshAOffset = 0u;
        for (uint64_t seq = 2u; seq <= 3u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().resolvedVertexBufferHandle.IsValid()) {
                meshAVb     = obs.back().resolvedVertexBufferHandle;
                meshAOffset = obs.back().resolvedVertexOffset;
                break;
            }
        }
        ASSERT_TRUE(meshAVb.IsValid());

        auto          *gatedCtx    = backend.LastContext();
        ASSERT_NE(gatedCtx, nullptr);
        const uint32_t nextOrdinal = gatedCtx->DispatchCount() + 1u;
        gatedCtx->HoldNextDispatch(nextOrdinal);
        ScopedReleaseEncode releaseGuard{gatedCtx};

        // Frame 4 uses meshA during Compose and pauses in actively encoding state.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 4u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(gatedCtx->WaitUntilHeld());
        }

        // Release meshA and create identically sized meshB while Frame 4 is still encoding.
        const uint64_t uploadBytesBeforeB = backend.Mock().GetTotalUploadCopyBytes();
        meshA      = RenderMesh{};
        auto meshB = host->CreateMesh(MakeBoxTriangleMesh(-2.f, 2.f, -2.f, 2.f, -2.f, 2.f, 4u), Uuid::Create(), 1u);
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle(), .probeMesh = meshB.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 5u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForPacketApplied(*orchestrator, 5u));
        }

        // Wait briefly for meshB's geometry upload to allocate from the pool while Frame 4 is still held.
        const auto uploadDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (backend.Mock().GetTotalUploadCopyBytes() <= uploadBytesBeforeB && std::chrono::steady_clock::now() < uploadDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        gatedCtx->ReleaseHeldEncode();
        ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 5u, true));

        // Probe meshB after upload completes to verify its slice did not collide with meshA's in-flight slice.
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 6u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 6u, true));
        }
        probe->EnrichFromGraph(gatedCtx->LastCompiledGraph());
        const auto obs6 = probe->TakeObservations();
        ASSERT_FALSE(obs6.empty());
        ASSERT_TRUE(obs6.back().resolvedVertexBufferHandle.IsValid());
        EXPECT_TRUE(obs6.back().resolvedVertexBufferHandle != meshAVb || obs6.back().resolvedVertexOffset != meshAOffset);

        meshB = RenderMesh{};
        inst  = RenderMaterialInstance{};
        mat   = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    // -------------------------------------------------------------------------
    // 2. Monotonic nextQueuedRevision (P1-10)
    // -------------------------------------------------------------------------

    TEST(MonotonicRevisionRrm, ThreeRapidMeshUpdatesInSingleBatchConvergeOnLatest)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderEntityId  entity{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mesh = host->CreateMesh(MakeBoxTriangleMesh(-1.f, 1.f, -1.f, 1.f, -1.f, 1.f), Uuid::Create(), 1u);
        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.5f), Uuid::Create(), 1u, 1u);
        auto inst = mat.GetDefaultInstance();
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_TRUE(inst.IsValid());
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("rev_scene")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{64u, 64u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 100.f);
            vd.cameraPosition = Vector3{0.f, 0.f, 10.f};
            vd.view           = MakeTranslation(0.f, 0.f, -10.f);
            pkt->commands.push_back(CreateView{view, vd});
            CreateRenderEntity ent;
            ent.id   = RenderEntityRef{scene, entity};
            ent.mesh = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
            pkt->commands.push_back(std::move(ent));
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Enqueue 3 rapid consecutive Update() calls BEFORE a single TrySubmit (before upload completes).
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeBoxTriangleMesh(-2.f, 2.f, -2.f, 2.f, -2.f, 2.f))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeBoxTriangleMesh(-3.f, 3.f, -3.f, 3.f, -3.f, 3.f))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeBoxTriangleMesh(-4.f, 4.f, -4.f, 4.f, -4.f, 4.f))));

        std::optional<AABB> finalBounds;
        for (uint64_t seq = 2u; seq <= 6u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && !obs.back().preparedObjects.empty() && obs.back().preparedObjects.front().worldBounds) {
                finalBounds = *obs.back().preparedObjects.front().worldBounds;
            }
        }
        ASSERT_TRUE(finalBounds.has_value());
        EXPECT_NEAR(finalBounds->min.x, -4.f, 1e-3f);
        EXPECT_NEAR(finalBounds->max.x, 4.f, 1e-3f);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        mesh = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(MonotonicRevisionRrm, ThreeRapidMeshUpdatesAcrossPacketsWhileUploadPendingConvergeOnLatest)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderEntityId  entity{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mesh = host->CreateMesh(MakeBoxTriangleMesh(-1.f, 1.f, -1.f, 1.f, -1.f, 1.f), Uuid::Create(), 1u);
        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.5f), Uuid::Create(), 1u, 1u);
        auto inst = mat.GetDefaultInstance();
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_TRUE(inst.IsValid());
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("rev_pending")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{64u, 64u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 100.f);
            vd.cameraPosition = Vector3{0.f, 0.f, 10.f};
            vd.view           = MakeTranslation(0.f, 0.f, -10.f);
            pkt->commands.push_back(CreateView{view, vd});
            CreateRenderEntity ent;
            ent.id   = RenderEntityRef{scene, entity};
            ent.mesh = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
            pkt->commands.push_back(std::move(ent));
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Hold uploads pending so slot->revision stays at 1 across 3 separate packets of updates.
        backend.SetDeferUploads(true);

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeBoxTriangleMesh(-2.f, 2.f, -1.f, 1.f, -1.f, 1.f))));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 2u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 2u, true));
        }

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeBoxTriangleMesh(-5.f, 5.f, -1.f, 1.f, -1.f, 1.f))));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 3u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 3u, true));
        }

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeBoxTriangleMesh(-9.f, 9.f, -1.f, 1.f, -1.f, 1.f))));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 4u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 4u, true));
        }

        // Release all deferred uploads; the 3rd update ([-9, 9]) MUST win.
        backend.ReleaseDeferredUploads();

        std::optional<AABB> finalBounds;
        for (uint64_t seq = 5u; seq <= 10u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && !obs.back().preparedObjects.empty() && obs.back().preparedObjects.front().worldBounds) {
                finalBounds = *obs.back().preparedObjects.front().worldBounds;
            }
        }
        ASSERT_TRUE(finalBounds.has_value());
        EXPECT_NEAR(finalBounds->min.x, -9.f, 1e-3f);
        EXPECT_NEAR(finalBounds->max.x, 9.f, 1e-3f);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        mesh = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(MonotonicRevisionRrm, ThreeRapidTextureHotReloadsBeforeUploadCompletionConvergeOnLatest)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        const Uuid            texKey = Uuid::Create();

        auto                    tex = host->CreateTextureWithMetadata(MakeSolidTextureData(2u, 2u, 10u, 10u, 10u, 255u), texKey, 1u, 1u);
        const RenderResourceKey resKey{texKey, 1u, 1u};
        auto                    mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.5f, &resKey), Uuid::Create(), 1u, 1u);
        auto                    inst = mat.GetDefaultInstance();
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Hold uploads pending and fire 3 consecutive hot-reloads with distinct extents & colors.
        backend.SetDeferUploads(true);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            host->HotReloadTexture(tex, MakeSolidTextureData(4u, 4u, 0xAAu, 0x00u, 0x00u, 0xFFu), 2u)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            host->HotReloadTexture(tex, MakeSolidTextureData(8u, 8u, 0x00u, 0xBBu, 0x00u, 0xFFu), 3u)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            host->HotReloadTexture(tex, MakeSolidTextureData(16u, 16u, 0x11u, 0x22u, 0xCCu, 0xFFu), 4u)));

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 2u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 2u, true));
        }

        backend.ReleaseDeferredUploads();

        Extent3D    finalExtent{};
        ImageHandle finalImage;
        for (uint64_t seq = 3u; seq <= 8u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty()) {
                finalExtent = obs.back().resolvedTextureExtent;
                finalImage  = obs.back().resolvedTextureImage;
            }
        }
        EXPECT_EQ(finalExtent.width, 16u);
        EXPECT_EQ(finalExtent.height, 16u);
        ASSERT_TRUE(finalImage.IsValid());
        const auto pixelsRes = backend.Mock().ReadMockImage(finalImage);
        ASSERT_TRUE(std::holds_alternative<std::vector<uint8_t>>(pixelsRes));
        const auto &pixels = std::get<std::vector<uint8_t>>(pixelsRes);
        ASSERT_GE(pixels.size(), 4u);
        EXPECT_EQ(pixels[0], 0x11u);
        EXPECT_EQ(pixels[1], 0x22u);
        EXPECT_EQ(pixels[2], 0xCCu);
        EXPECT_EQ(pixels[3], 0xFFu);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        tex  = RenderTexture{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().images, 0u);
    }

    // -------------------------------------------------------------------------
    // 3. ApplyResourceOps per-op failure isolation & transactional overrides (P1-11, N9)
    // -------------------------------------------------------------------------

    TEST(ApplyResourceOpsIsolation, InvalidOpInBatchDoesNotAbortSubsequentValidOps)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.25f), Uuid::Create(), 1u, 1u);
        auto inst = mat.CreateInstance();
        auto tex1 = host->CreateTexture(MakeSolidTextureData(4u, 4u, 10u, 20u, 30u, 255u), Uuid::Create(), 1u);
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Queue valid op, then several invalid ops, then subsequent valid ops in the exact same batch.
        auto meshBefore = host->CreateMesh(MakeBoxTriangleMesh(-1.f, 1.f, -1.f, 1.f, -1.f, 1.f), Uuid::Create(), 1u);
        (void)inst.SetFloat(Name("nonexistent_param"), 9.0f);
        (void)inst.SetInt(Name("roughness"), 77); // Type mismatch against FLOAT field.
        (void)inst.ResetOverride(Name("unknown_reset_field"));

        TextureSubRegionUpdate badSub;
        badSub.offset = Offset3D{100, 100, 0}; // Out-of-bounds for 4x4 texture.
        badSub.extent = Extent3D{4u, 4u, 1u};
        badSub.pixels = std::make_shared<std::vector<uint8_t>>(64u, 0xFFu);
        (void)tex1.UpdateSubRegion(badSub);

        // Sibling valid ops queued AFTER the invalid ops MUST still apply despite packet 2 failing validation.
        auto meshAfter = host->CreateMesh(MakeBoxTriangleMesh(-2.f, 2.f, -2.f, 2.f, -2.f, 2.f), Uuid::Create(), 1u);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.42f)));
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle(), .probeMesh = meshAfter.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 2u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForPacketFailure(*orchestrator, 2u));
            EXPECT_EQ(orchestrator->GetState(), OrchestratorState::RUNNING);
        }

        for (uint64_t seq = 3u; seq <= 4u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obs = probe->TakeObservations();
        ASSERT_FALSE(obs.empty());
        EXPECT_NEAR(obs.back().observedParamRoughness, 0.42f, 1e-4f);
        EXPECT_TRUE(obs.back().resolvedVertexBufferHandle.IsValid());

        meshBefore = RenderMesh{};
        meshAfter  = RenderMesh{};
        tex1       = RenderTexture{};
        inst       = RenderMaterialInstance{};
        mat        = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(ApplyResourceOpsIsolation, FailedMaterialOverrideAndFailedGpuSyncPreserveBindingVersionAndSync)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.25f), Uuid::Create(), 1u, 1u);
        auto inst = mat.CreateInstance();
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obsBase = probe->TakeObservations();
        ASSERT_FALSE(obsBase.empty());
        ASSERT_TRUE(obsBase.back().materialBinding.has_value());
        const uint64_t baseVersion = obsBase.back().materialBinding->instanceVersion;
        EXPECT_NEAR(obsBase.back().observedParamRoughness, 0.25f, 1e-4f);

        // 1. Invalid field / type override emits RendererFailure on seq 2 without bumping version or altering GPU bytes.
        (void)inst.SetFloat(Name("does_not_exist"), 0.99f);
        (void)inst.SetInt(Name("roughness"), 123);
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 2u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForPacketFailure(*orchestrator, 2u));
            EXPECT_EQ(orchestrator->GetState(), OrchestratorState::RUNNING);
        }
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 3u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 3u, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obsInvalid = probe->TakeObservations();
        ASSERT_FALSE(obsInvalid.empty());
        ASSERT_TRUE(obsInvalid.back().materialBinding.has_value());
        EXPECT_EQ(obsInvalid.back().materialBinding->instanceVersion, baseVersion);
        EXPECT_NEAR(obsInvalid.back().observedParamRoughness, 0.25f, 1e-4f);

        // 2. Inject GPU WriteHostBuffer failure during valid override -> transactional rollback, bindingVersion unchanged (N9).
        backend.FailNextWriteHostBuffer(1u);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.88f)));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 4u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForPacketFailure(*orchestrator, 4u));
            EXPECT_EQ(orchestrator->GetState(), OrchestratorState::RUNNING);
        }
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 5u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 5u, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obsSyncFail = probe->TakeObservations();
        ASSERT_FALSE(obsSyncFail.empty());
        ASSERT_TRUE(obsSyncFail.back().materialBinding.has_value());
        EXPECT_EQ(obsSyncFail.back().materialBinding->instanceVersion, baseVersion);
        EXPECT_NEAR(obsSyncFail.back().observedParamRoughness, 0.25f, 1e-4f);

        // 3. Subsequent valid override with healthy backend succeeds, bumps version, and writes 0.55f.
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("roughness"), 0.55f)));
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 6u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 6u, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obsRecovered = probe->TakeObservations();
        ASSERT_FALSE(obsRecovered.empty());
        ASSERT_TRUE(obsRecovered.back().materialBinding.has_value());
        EXPECT_GT(obsRecovered.back().materialBinding->instanceVersion, baseVersion);
        EXPECT_NEAR(obsRecovered.back().observedParamRoughness, 0.55f, 1e-4f);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(ApplyResourceOpsIsolation, FailedUploadStatusDoesNotStallSubsequentUploads)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        FrameOrchestratorInit init;
        init.resourceBudget.maxInflightUploadBytes = 8192u;
        auto orchRes                               = FrameOrchestrator::Create(backend, init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        // Fail the first texture upload with UploadStatus::FAILED.
        backend.FailNextUploadQueryAsFailed(1u);
        auto failingTex = host->CreateTexture(MakeSolidTextureData(32u, 32u, 255u, 0u, 0u, 255u), Uuid::Create(), 1u);

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Second texture must not stall on upload budget after the failed upload is retired.
        const Uuid              okKey = Uuid::Create();
        auto                    okTex = host->CreateTextureWithMetadata(MakeSolidTextureData(32u, 32u, 0u, 255u, 0u, 255u), okKey, 1u, 1u);
        const RenderResourceKey okResKey{okKey, 1u, 1u};
        auto                    mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.5f, &okResKey), Uuid::Create(), 1u, 1u);
        auto                    inst = mat.GetDefaultInstance();
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle()});

        Extent3D okExtent{};
        for (uint64_t seq = 2u; seq <= 6u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty()) {
                okExtent = obs.back().resolvedTextureExtent;
            }
        }
        EXPECT_EQ(okExtent.width, 32u);
        EXPECT_EQ(okExtent.height, 32u);

        failingTex = RenderTexture{};
        okTex      = RenderTexture{};
        inst       = RenderMaterialInstance{};
        mat        = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().images, 0u);
    }

    // -------------------------------------------------------------------------
    // 4. MeshSlot::boundsVersion (P1-9)
    // -------------------------------------------------------------------------

    TEST(MeshBoundsVersion, LateArrivingMeshUploadAndRenderMeshUpdateRefreshPreparedMeshBoundsAndCulling)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderEntityId  entity{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.5f), Uuid::Create(), 1u, 1u);
        auto inst = mat.GetDefaultInstance();
        ASSERT_TRUE(inst.IsValid());

        // Hold initial upload pending to test late-arriving mesh upload bounds refresh.
        backend.SetDeferUploads(true);
        auto mesh = host->CreateMesh(MakeBoxTriangleMesh(-0.5f, 0.5f, -0.5f, 0.5f, -0.5f, 0.5f), Uuid::Create(), 1u);
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp});

        // Entity sits at (10, 0, -5); camera at origin looking along -Z with 90-deg FOV -> visible X at z=-5 is [-5, +5].
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("bounds_scene")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{64u, 64u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.view           = RenderIdentityMatrix();
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 100.f);
            vd.cameraPosition = Vector3{0.f, 0.f, 0.f};
            pkt->commands.push_back(CreateView{view, vd});

            CreateRenderEntity ent;
            ent.id    = RenderEntityRef{scene, entity};
            ent.world = MakeTranslation(10.f, 0.f, -5.f);
            ent.mesh  = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
            pkt->commands.push_back(std::move(ent));
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Release initial upload with ZERO entity commands: bounds must refresh to [9.5, 10.5] and entity stays culled.
        backend.ReleaseDeferredUploads();
        bool culledWithSmallBounds = false;
        for (uint64_t seq = 2u; seq <= 4u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().preparedDraws.empty()) {
                culledWithSmallBounds = true;
            }
        }
        EXPECT_TRUE(culledWithSmallBounds);

        // Expand local AABB to [-8, 8] -> world X becomes [2, 18], intersecting frustum [-5, +5] with ZERO entity commands!
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            mesh.Update(MakeBoxTriangleMesh(-8.f, 8.f, -1.f, 1.f, -1.f, 1.f))));

        bool                unCulled = false;
        std::optional<AABB> expandedBounds;
        for (uint64_t seq = 5u; seq <= 8u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && !obs.back().preparedDraws.empty()) {
                unCulled = true;
                if (!obs.back().preparedObjects.empty()) {
                    expandedBounds = obs.back().preparedObjects.front().worldBounds;
                }
                break;
            }
        }
        EXPECT_TRUE(unCulled);
        ASSERT_TRUE(expandedBounds.has_value());
        EXPECT_NEAR(expandedBounds->min.x, 2.f, 1e-3f);
        EXPECT_NEAR(expandedBounds->max.x, 18.f, 1e-3f);

        // Shrink local AABB back to [-0.2, 0.2] with ZERO entity commands -> MUST re-cull!
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            mesh.Update(MakeBoxTriangleMesh(-0.2f, 0.2f, -0.2f, 0.2f, -0.2f, 0.2f))));

        bool reCulled = false;
        for (uint64_t seq = 9u; seq <= 12u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().preparedDraws.empty()) {
                reCulled = true;
                break;
            }
        }
        EXPECT_TRUE(reCulled);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        mesh = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    // -------------------------------------------------------------------------
    // 5. Non-bindless texture release-and-recreate recovery (P1-14)
    // -------------------------------------------------------------------------

    TEST(NonBindlessRecovery, ReleaseAndRecreateTextureUnderSameAssetKeyRebindsSubscribedMaterials)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit             = false;
        mockCfg.capabilities.bindless            = BindlessCapability::NONE;
        mockCfg.capabilities.maxBindlessResources = 0u;
        mockCfg.capabilities.maxBindlessSamplers  = 0u;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const ViewportId      vp{0u, 1u};
        const RenderFeatureId featId{0u, 1u};
        const Uuid            sharedKey = Uuid::Create();
        const RenderResourceKey texResKey{sharedKey, 1u, 1u};

        auto tex1  = host->CreateTextureWithMetadata(MakeSolidTextureData(4u, 4u, 200u, 10u, 10u, 255u, false), sharedKey, 1u, 1u);
        auto mat   = host->CreateMaterialWithData(MakeTestMaterialData(0.5f, &texResKey), Uuid::Create(), 1u, 1u);
        auto inst  = mat.GetDefaultInstance();
        auto inst2 = mat.CreateInstance();
        ASSERT_TRUE(inst2.IsValid());
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst.GetHandle()});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM}});
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        ImageHandle tex1Handle;
        for (uint64_t seq = 2u; seq <= 4u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().materialBinding && obs.back().resolvedTextureExtent.width == 4u) {
                EXPECT_FALSE(obs.back().materialBinding->usesBindless);
                tex1Handle = obs.back().resolvedTextureImage;
                break;
            }
        }
        ASSERT_TRUE(tex1Handle.IsValid());

        // Release tex1 so material falls back to 1x1 fallback texture.
        tex1 = RenderTexture{};
        uint64_t fallbackVersion = 0u;
        Extent3D fallbackExtent{};
        for (uint64_t seq = 5u; seq <= 7u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().materialBinding) {
                fallbackExtent  = obs.back().resolvedTextureExtent;
                fallbackVersion = obs.back().materialBinding->instanceVersion;
            }
        }
        EXPECT_EQ(fallbackExtent.width, 1u);
        EXPECT_EQ(fallbackExtent.height, 1u);

        // Recreate a NEW RenderTexture under the SAME assetKey without manually calling inst.SetTexture().
        auto tex2 = host->CreateTextureWithMetadata(MakeSolidTextureData(8u, 8u, 20u, 220u, 40u, 255u, false), sharedKey, 2u, 1u);
        ASSERT_TRUE(tex2.IsValid());

        Extent3D    recoveredExtent{};
        ImageHandle recoveredHandle;
        uint64_t    recoveredVersion = 0u;
        for (uint64_t seq = 8u; seq <= 12u; ++seq) {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = seq;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
            const auto obs = probe->TakeObservations();
            if (!obs.empty() && obs.back().materialBinding) {
                recoveredExtent  = obs.back().resolvedTextureExtent;
                recoveredHandle  = obs.back().resolvedTextureImage;
                recoveredVersion = obs.back().materialBinding->instanceVersion;
                if (recoveredExtent.width == 8u) {
                    break;
                }
            }
        }
        EXPECT_EQ(recoveredExtent.width, 8u);
        EXPECT_EQ(recoveredExtent.height, 8u);
        EXPECT_TRUE(recoveredHandle.IsValid());
        EXPECT_NE(recoveredHandle, tex1Handle);
        EXPECT_GT(recoveredVersion, fallbackVersion);

        // Verify sibling instance subscribed to the same asset key also recovered to tex2.
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .probeMaterial = inst2.GetHandle()});
        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 13u;
            pkt->extensions.push_back(MakeProbePayload(probe->GetName(), vp));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 13u, true));
        }
        probe->EnrichFromGraph(backend.LastContext()->LastCompiledGraph());
        const auto obsInst2 = probe->TakeObservations();
        ASSERT_FALSE(obsInst2.empty());
        EXPECT_EQ(obsInst2.back().resolvedTextureExtent.width, 8u);
        EXPECT_EQ(obsInst2.back().resolvedTextureImage, recoveredHandle);

        tex2  = RenderTexture{};
        inst2 = RenderMaterialInstance{};
        inst  = RenderMaterialInstance{};
        mat   = RenderMaterial{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().images, 0u);
    }

    // -------------------------------------------------------------------------
    // 6. Lazy cached handle-primary SceneGeometrySnapshot (N1, P1-8)
    // -------------------------------------------------------------------------

    TEST(LazySceneGeometrySnapshot, StaticGiSceneZeroEagerTriangleMeshBuildsAndCachesResolve)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderEntityId  entity{0u, 1u};
        const RenderFeatureId featId{0u, 1u};

        std::atomic<uint32_t> loaderCalls{0u};
        auto                  cpuLoader = [&loaderCalls]() -> std::shared_ptr<const CpuPickableGeometry> {
            loaderCalls.fetch_add(1u, std::memory_order_relaxed);
            auto geom       = std::make_shared<CpuPickableGeometry>();
            geom->positions = {Vector3{1.f, 0.f, 0.f}, Vector3{2.f, 0.f, 0.f}, Vector3{1.f, 1.f, 0.f}};
            geom->indices   = {0u, 1u, 2u};
            geom->subMeshes = {CpuSubMeshRange{0u, 3u, 0u, 0u}};
            geom->bounds    = AABB{Vector3{1.f, 0.f, 0.f}, Vector3{2.f, 1.f, 0.f}};
            return geom;
        };

        auto mesh = host->CreateMeshWithMetadata(
            MakeBoxTriangleMesh(1.f, 2.f, 0.f, 1.f, 0.f, 0.f), Uuid::Create(), 1u, 1u, {}, cpuLoader);
        auto mat  = host->CreateMaterialWithData(MakeTestMaterialData(0.5f), Uuid::Create(), 1u, 1u);
        auto inst = mat.GetDefaultInstance();
        ASSERT_TRUE(mesh.IsValid());
        ASSERT_TRUE(inst.IsValid());
        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .callResolveSceneGeometry = false});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("gi_lazy_scene")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{32u, 32u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 100.f);
            vd.cameraPosition = Vector3{0.f, 0.f, 10.f};
            vd.view           = MakeTranslation(0.f, 0.f, -10.f);
            pkt->commands.push_back(CreateView{view, vd});
            CreateRenderEntity ent;
            ent.id   = RenderEntityRef{scene, entity};
            ent.mesh = RenderMeshDesc{.meshHandle = mesh.GetHandle(), .materialHandle = inst.GetHandle()};
            pkt->commands.push_back(std::move(ent));
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});

            FrameExtensionPayload giReq;
            giReq.feature              = probe->GetName();
            giReq.outputs              = {vp};
            giReq.requireSceneGeometry = true;
            pkt->extensions.push_back(std::move(giReq));

            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Run 10 static frames with requireSceneGeometry=true while NOT calling Resolve(): zero eager builds!
        for (uint64_t seq = 2u; seq <= 11u; ++seq) {
            auto                  pkt = std::make_unique<FramePacket>();
            pkt->sequence             = seq;
            FrameExtensionPayload giReq;
            giReq.feature              = probe->GetName();
            giReq.outputs              = {vp};
            giReq.requireSceneGeometry = true;
            pkt->extensions.push_back(std::move(giReq));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            ASSERT_FALSE(obs.empty());
            EXPECT_TRUE(obs.back().hadSceneGeometryResolver);
        }
        EXPECT_EQ(loaderCalls.load(std::memory_order_relaxed), 0u);

        // Now call Resolve() twice on Frame 12 and once on Frame 13 (unchanged revision): build once and cache!
        probe->SetConfig(RrmProbeFeature::Config{
            .viewport = vp, .callResolveSceneGeometry = true, .callResolveSceneGeometryTwice = true});

        const TriangleMesh *firstGeomPtr = nullptr;
        for (uint64_t seq = 12u; seq <= 13u; ++seq) {
            auto                  pkt = std::make_unique<FramePacket>();
            pkt->sequence             = seq;
            FrameExtensionPayload giReq;
            giReq.feature              = probe->GetName();
            giReq.outputs              = {vp};
            giReq.requireSceneGeometry = true;
            pkt->extensions.push_back(std::move(giReq));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, seq, true));
            const auto obs = probe->TakeObservations();
            ASSERT_FALSE(obs.empty());
            ASSERT_EQ(obs.back().resolvedGeometry.size(), 1u);
            ASSERT_NE(obs.back().resolvedGeometry.front().geometry, nullptr);
            if (seq == 12u) {
                firstGeomPtr = obs.back().resolvedGeometry.front().geometry.get();
            } else {
                EXPECT_EQ(obs.back().resolvedGeometry.front().geometry.get(), firstGeomPtr);
            }
        }
        EXPECT_EQ(loaderCalls.load(std::memory_order_relaxed), 1u);

        inst = RenderMaterialInstance{};
        mat  = RenderMaterial{};
        mesh = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(LazySceneGeometrySnapshot, TwoPureL2ProxiesWithEmptyAssetKeyResolveDistinctlyWithoutCollision)
    {
        MockRenderBackendConfig mockCfg;
        mockCfg.autoCompleteOnSubmit = false;
        InterceptingBackend backend(mockCfg);

        auto orchRes = FrameOrchestrator::Create(backend, FrameOrchestratorInit{});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(orchRes));
        auto host         = orchestrator->GetResourceHost();
        auto probe        = std::make_shared<RrmProbeFeature>(backend.Mock());

        const SceneId         scene{0u, 1u};
        const ViewId          view{0u, 1u};
        const ViewportId      vp{0u, 1u};
        const RenderEntityId  entityA{0u, 1u};
        const RenderEntityId  entityB{1u, 1u};
        const RenderFeatureId featId{0u, 1u};

        // Both meshes have EMPTY assetKey (Uuid{}) and identical revision=1; only their MeshResHandle differs.
        auto meshA = host->CreateMesh(MakeBoxTriangleMesh(10.f, 12.f, 0.f, 2.f, 0.f, 0.f, 0u), Uuid{}, 1u);
        auto meshB = host->CreateMesh(MakeBoxTriangleMesh(-50.f, -45.f, 0.f, 3.f, 0.f, 0.f, 1u), Uuid{}, 1u);
        auto mat   = host->CreateMaterialWithData(MakeTestMaterialData(0.5f), Uuid::Create(), 1u, 1u);
        auto inst  = mat.GetDefaultInstance();
        ASSERT_TRUE(meshA.IsValid());
        ASSERT_TRUE(meshB.IsValid());
        ASSERT_TRUE(inst.IsValid());
        ASSERT_NE(meshA.GetHandle(), meshB.GetHandle());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(meshA.SubscribeCpuGeometry()));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(meshB.SubscribeCpuGeometry()));

        probe->SetConfig(RrmProbeFeature::Config{.viewport = vp, .callResolveSceneGeometry = true});

        {
            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->commands.push_back(CreateScene{scene, SceneDesc{Name("empty_key_gi_scene")}});
            pkt->commands.push_back(CreateViewport{vp, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{32u, 32u}, PixelFormat::RGBA8_UNORM}});
            ViewDesc vd;
            vd.scene          = scene;
            vd.output         = vp;
            vd.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
            vd.cameraPosition = Vector3{0.f, 0.f, 80.f};
            vd.view           = MakeTranslation(0.f, 0.f, -80.f);
            pkt->commands.push_back(CreateView{view, vd});

            CreateRenderEntity entA;
            entA.id   = RenderEntityRef{scene, entityA};
            entA.mesh = RenderMeshDesc{.meshHandle = meshA.GetHandle(), .materialHandle = inst.GetHandle()};
            pkt->commands.push_back(std::move(entA));

            CreateRenderEntity entB;
            entB.id   = RenderEntityRef{scene, entityB};
            entB.mesh = RenderMeshDesc{.meshHandle = meshB.GetHandle(), .materialHandle = inst.GetHandle()};
            pkt->commands.push_back(std::move(entB));

            pkt->featureCommands.push_back(RegisterRenderFeature{featId, probe->GetName(), probe});

            FrameExtensionPayload giReq;
            giReq.feature              = probe->GetName();
            giReq.outputs              = {vp};
            giReq.requireSceneGeometry = true;
            pkt->extensions.push_back(std::move(giReq));

            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 1u, true));
        }

        // Run Frame 2 after uploads settle and inspect resolved TriangleMeshes for both entities.
        {
            auto                  pkt = std::make_unique<FramePacket>();
            pkt->sequence             = 2u;
            FrameExtensionPayload giReq;
            giReq.feature              = probe->GetName();
            giReq.outputs              = {vp};
            giReq.requireSceneGeometry = true;
            pkt->extensions.push_back(std::move(giReq));
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            ASSERT_TRUE(WaitForSequenceCompletion(*orchestrator, backend, 2u, true));
        }

        const auto obs = probe->TakeObservations();
        ASSERT_FALSE(obs.empty());
        const auto &resolved = obs.back().resolvedGeometry;
        ASSERT_EQ(resolved.size(), 2u);

        const TriangleMesh *geomA = nullptr;
        const TriangleMesh *geomB = nullptr;
        for (const auto &entry : resolved) {
            ASSERT_NE(entry.geometry, nullptr);
            if (entry.instance.entity.entity == entityA) {
                geomA = entry.geometry.get();
            } else if (entry.instance.entity.entity == entityB) {
                geomB = entry.geometry.get();
            }
        }
        ASSERT_NE(geomA, nullptr);
        ASSERT_NE(geomB, nullptr);
        EXPECT_NE(geomA, geomB);

        ASSERT_FALSE(geomA->views.empty());
        ASSERT_FALSE(geomB->views.empty());
        EXPECT_EQ(geomA->views[0].numTris, 1u);
        EXPECT_EQ(geomB->views[0].numTris, 2u);

        Triangle triA;
        Triangle triB;
        ASSERT_TRUE(geomA->TryGetTriangle(0u, 0u, triA));
        ASSERT_TRUE(geomB->TryGetTriangle(0u, 0u, triB));
        EXPECT_GE(triA.v[0].x, 9.9f);
        EXPECT_LE(triB.v[0].x, -44.9f);

        (void)meshA.UnsubscribeCpuGeometry();
        (void)meshB.UnsubscribeCpuGeometry();
        inst  = RenderMaterialInstance{};
        mat   = RenderMaterial{};
        meshA = RenderMesh{};
        meshB = RenderMesh{};
        orchestrator->RequestShutdown();
        orchestrator->Join();
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

} // namespace sky::aurora::blind_test
