// Blind GoogleTest contract suite for simplified Aurora L2-L4 Renderer contracts.
// Targets openspec/changes/simplify-aurora-render-stack/specs/aurora-renderer/spec.md.

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RenderResourceTypes.h>
#include <aurora/renderer/RendererTypes.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <common/MockRenderBackend.h>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include "renderer/FrameOrchestrator.h"
#include "renderer/RenderThreadSystem.h"
#include "renderer/graph/FrameComposer.h"
#include "renderer/graph/FrameGraphBuilder.h"
#include "renderer/prepare/PreparedScene.h"
#include "renderer/resource/RenderResourceManager.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {
    namespace {

        // Compile-time C++20 contract concepts for simplified L2-L4 Renderer APIs.

        template <class T>
        concept HasDeviceEpochMember = requires(const T &v) { v.deviceEpoch; };

        template <class T>
        concept HasGetDeviceEpochMethod = requires(const T &v) { v.GetDeviceEpoch(); };

        template <class T>
        concept HasEpochMember = requires(const T &v) { v.epoch; };

        template <class T>
        concept HasBackgroundPoolMethod = requires(T &v) { v.BackgroundPool(); };

        template <class T>
        concept HasBackgroundWorkerCountMethod = requires(const T &v) { v.BackgroundWorkerCount(); };

        template <class T>
        concept HasAsyncCompletionsMethod = requires(T &v) { v.AsyncCompletions(); };

        template <class T>
        concept HasSubmitBackgroundJobMethod = requires(T &v) { v.SubmitBackgroundJob([](auto &) {}); };

        template <class T>
        concept HasInFlightBackgroundJobsMethod = requires(const T &v) { v.InFlightBackgroundJobs(); };

        template <class T>
        concept HasGetBackgroundWorkerContextMethod = requires(const T &v) { v.GetBackgroundWorkerContext(0u); };

        template <class T>
        concept HasBackgroundWorkersField = requires(const T &v) { v.backgroundWorkers; };

        template <class E>
        concept HasAsyncJobDoneBit = requires { E::ASYNC_JOB_DONE; };

        template <class T>
        concept HasRequestTextureLoad = requires(T &v, TextureResHandle h, Uuid id) {
            v.RequestTextureLoad(h, id, uint64_t{1}, [](auto &) -> std::variant<FrameError, DecodedTextureData> { return FrameError{}; });
        };

        template <class T>
        concept HasRequestTextureHotReload = requires(T &v, TextureResHandle h) {
            v.RequestTextureHotReload(h, uint64_t{2}, [](auto &) -> std::variant<FrameError, DecodedTextureData> { return FrameError{}; });
        };

        template <class T>
        concept HasRequestMeshLoad = requires(T &v, MeshResHandle h, Uuid id) {
            v.RequestMeshLoad(h, id, uint64_t{1}, [](auto &) { return FrameError{}; });
        };

        template <class T>
        concept HasRequestMeshHotReload = requires(T &v, MeshResHandle h) {
            v.RequestMeshHotReload(h, uint64_t{2}, [](auto &) { return FrameError{}; });
        };

        template <class T>
        concept HasRequestMaterialInstancePack = requires(T &v, MaterialInstanceResHandle ih, Uuid id, MaterialTemplateResHandle th) {
            v.RequestMaterialInstancePack(ih, id, uint64_t{1}, th, [](auto &) -> std::variant<FrameError, MaterialParamBlob> { return FrameError{}; });
        };

        template <class T>
        concept HasApplyMaterialInstanceBlob =
            requires(T &v, MaterialInstanceResHandle ih, Uuid id, MaterialTemplateResHandle th, MaterialParamBlob blob, SceneSurfaceFacts facts) {
                v.ApplyMaterialInstanceBlob(ih, id, uint64_t{1}, th, std::move(blob), facts);
            };

        template <class T>
        concept HasAddTextureRef = requires(T &v, TextureResHandle h) { v.AddTextureRef(h); };

        template <class T>
        concept HasReleaseTextureRef = requires(T &v, TextureResHandle h) { v.ReleaseTextureRef(h); };

        template <class T>
        concept HasAddMeshRef = requires(T &v, MeshResHandle h) { v.AddMeshRef(h); };

        template <class T>
        concept HasReleaseMeshRef = requires(T &v, MeshResHandle h) { v.ReleaseMeshRef(h); };

        template <class T>
        concept HasEvictOverBudget = requires(T &v) { v.EvictOverBudget(); };

        template <class T>
        concept HasInLruField = requires(const T &v) { v.inLru; };

        template <class T>
        concept HasCreatePersistentBuffer = requires(T &v, const BackendBufferDesc &desc) { v.CreatePersistentBuffer(desc); };

        template <class T>
        concept HasCreatePersistentImage = requires(T &v, const BackendImageDesc &desc) { v.CreatePersistentImage(desc); };

        template <class T>
        concept HasFindResidentMesh = requires(const T &v, const RenderResourceKey &k) { v.FindResidentMesh(k); };

        template <class T>
        concept HasFindResidentMaterialKey = requires(const T &v, const RenderResourceKey &k) { v.FindResidentMaterialKey(k); };

        template <class T>
        concept HasFindMeshHandleByKey = requires(const T &v, const RenderResourceKey &k) { v.FindMeshHandleByKey(k); };

        template <class T>
        concept HasFindMaterialInstanceHandleByKey = requires(const T &v, const RenderResourceKey &k) { v.FindMaterialInstanceHandleByKey(k); };

        template <class T>
        concept HasFindMeshMetadata = requires(const T &v, const RenderResourceKey &k) { v.FindMeshMetadata(k); };

        template <class E>
        concept HasPartialResidentState = requires { E::PARTIAL_RESIDENT; };

        template <class E>
        concept HasLoadingCpuState = requires { E::LOADING_CPU; };

        template <class E>
        concept HasEndSentinel = requires { E::END; };

        template <class T>
        concept HasAllowHeadlessEmptySubmit = requires(const T &v) { v.allowHeadlessEmptySubmit; };

        template <class T>
        concept HasAutoShutdownOnDeviceLost = requires(const T &v) { v.autoShutdownOnDeviceLost; };

        template <class T>
        concept HasOnEncodeTask = requires(const T &v) { v.onEncodeTask; };

        template <class T>
        concept HasOnPrepareTask = requires(const T &v) { v.onPrepareTask; };

        template <class T>
        concept HasRequestCancelPrepare = requires(T &v) { v.RequestCancelPrepare(); };

        template <class T>
        concept HasRegisterSharedViewOutput = requires(T &v, ViewportId vp) { v.RegisterSharedViewOutput(vp, nullptr); };

        template <class T>
        concept HasUnregisterSharedViewOutput = requires(T &v, ViewportId vp) { v.UnregisterSharedViewOutput(vp); };

        template <class E>
        concept HasOrchestratorDeviceLost = requires { E::DEVICE_LOST; };

        template <class T>
        concept HasPreparedResourcesField = requires(const T &v) { v.resources; };

        template <class T>
        concept HasLegacyDrawsField = requires(const T &v) { v.draws; };

        template <class T>
        concept HasLegacyShadowCastersField = requires(const T &v) { v.shadowCasters; };

        template <class T>
        concept HasPreparedDrawsAndShadows = requires(const T &v) {
            v.preparedDraws;
            v.preparedShadowCasters;
            v.preparedObjects;
            v.lights;
            v.sceneGeometry;
            v.sceneLights;
        };

        template <class T>
        concept HasOnRetired = requires(T &v) { v.OnRetired(); };

        template <class T>
        concept HasOnDeviceReset = requires(T &v) { v.OnDeviceReset(); };

        template <class T>
        concept HasAddImage = requires(T &v, RenderResourceKey k, GraphImageHandle h) { v.AddImage(k, h); };

        template <class T>
        concept HasAddSharedViewOutput = requires(T &v, ViewportId vp) { v.AddSharedViewOutput(vp, nullptr); };

        template <class T>
        concept HasCustomPass = requires { &T::Custom; };

        template <class T>
        concept HasAttachDetach = requires(T &v) {
            v.Attach();
            v.Detach();
            v.IsAttached();
        };

        template <class T>
        concept HasExecuteFrame = requires { &T::ExecuteFrame; };

        template <class T>
        concept HasSubmitUploadBatch = requires { &T::SubmitUploadBatch; };

        template <class T>
        concept HasSetUploadCompletionNotify = requires { &T::SetUploadCompletionNotify; };

        template <class T>
        concept HasCreateSharedResources = requires { &T::CreateSharedImage; } || requires { &T::CreateSharedBuffer; };

        template <class T>
        concept HasNewCreateMeshWithMetadata = requires(T &h, MeshGeometryData d, Uuid id) {
            { h.CreateMeshWithMetadata(std::move(d), id, uint64_t{1}, uint64_t{1}) } -> std::same_as<RenderMesh>;
        };

        template <class T>
        concept HasOldCreateMeshWithMetadataEpoch = requires(T &h, MeshGeometryData d, Uuid id) {
            h.CreateMeshWithMetadata(std::move(d), id, uint64_t{1}, uint64_t{1}, uint64_t{1});
        };

        template <class T>
        concept HasNewCreateTextureWithMetadata = requires(T &h, DecodedTextureData d, Uuid id) {
            { h.CreateTextureWithMetadata(std::move(d), id, uint64_t{1}, uint64_t{1}) } -> std::same_as<RenderTexture>;
        };

        template <class T>
        concept HasOldCreateTextureWithMetadataEpoch = requires(T &h, DecodedTextureData d, Uuid id) {
            h.CreateTextureWithMetadata(std::move(d), id, uint64_t{1}, uint64_t{1}, uint64_t{1});
        };

        template <class T>
        concept HasNewCreateMaterialWithData = requires(T &h, std::shared_ptr<const RenderMaterialData> d, Uuid id) {
            { h.CreateMaterialWithData(std::move(d), id, uint64_t{1}, uint64_t{1}) } -> std::same_as<RenderMaterial>;
        };

        template <class T>
        concept HasOldCreateMaterialWithDataEpoch = requires(T &h, std::shared_ptr<const RenderMaterialData> d, Uuid id) {
            h.CreateMaterialWithData(std::move(d), id, uint64_t{1}, uint64_t{1}, uint64_t{1});
        };

        template <class T>
        concept HasNewCreateMaterialInstanceWithData =
            requires(T &h, const RenderMaterial &m, std::shared_ptr<const RenderMaterialData> d, Uuid id) {
                { h.CreateMaterialInstanceWithData(m, std::move(d), id, uint64_t{1}, uint64_t{1}) } -> std::same_as<RenderMaterialInstance>;
            };

        template <class T>
        concept HasOldCreateMaterialInstanceWithDataEpoch =
            requires(T &h, const RenderMaterial &m, std::shared_ptr<const RenderMaterialData> d, Uuid id) {
                h.CreateMaterialInstanceWithData(m, std::move(d), id, uint64_t{1}, uint64_t{1}, uint64_t{1});
            };

        // --- No deviceEpoch across L1-L4 ---
        static_assert(!HasDeviceEpochMember<RendererInfo>);
        static_assert(!HasDeviceEpochMember<RenderResourceKey>);
        static_assert(!HasDeviceEpochMember<ResourceOp>);
        static_assert(!HasDeviceEpochMember<FramePersistentImage>);
        static_assert(!HasDeviceEpochMember<FramePersistentBuffer>);
        static_assert(!HasDeviceEpochMember<TextureResourceSlot>);
        static_assert(!HasDeviceEpochMember<MeshResourceSlot>);
        static_assert(!HasDeviceEpochMember<MaterialTemplateSlot>);
        static_assert(!HasDeviceEpochMember<MaterialInstanceSlot>);

        static_assert(!HasGetDeviceEpochMethod<FrameGraphServices>);
        static_assert(!HasGetDeviceEpochMethod<FrameGraphBuildContext>);
        static_assert(!HasGetDeviceEpochMethod<ForwardingFrameGraphBuildContext>);
        static_assert(!HasGetDeviceEpochMethod<FrameComposer>);
        static_assert(!HasGetDeviceEpochMethod<IRenderBackend>);
        static_assert(!HasGetDeviceEpochMethod<FramePersistentImage>);
        static_assert(!HasGetDeviceEpochMethod<FramePersistentBuffer>);

        static_assert(!HasEpochMember<BufferHandle>);
        static_assert(!HasEpochMember<ImageHandle>);
        static_assert(!HasEpochMember<SamplerHandle>);
        static_assert(!HasEpochMember<ShaderHandle>);
        static_assert(!HasEpochMember<SurfaceHandle>);
        static_assert(!HasEpochMember<BackendFrameSlot>);

        static_assert(HasNewCreateMeshWithMetadata<RenderResourceHost>);
        static_assert(!HasOldCreateMeshWithMetadataEpoch<RenderResourceHost>);
        static_assert(HasNewCreateTextureWithMetadata<RenderResourceHost>);
        static_assert(!HasOldCreateTextureWithMetadataEpoch<RenderResourceHost>);
        static_assert(HasNewCreateMaterialWithData<RenderResourceHost>);
        static_assert(!HasOldCreateMaterialWithDataEpoch<RenderResourceHost>);
        static_assert(HasNewCreateMaterialInstanceWithData<RenderResourceHost>);
        static_assert(!HasOldCreateMaterialInstanceWithDataEpoch<RenderResourceHost>);

        // --- Two-thread-domain RenderThreadSystem (zero background pool) ---
        static_assert(!HasBackgroundPoolMethod<RenderThreadSystem>);
        static_assert(!HasBackgroundWorkerCountMethod<RenderThreadSystem>);
        static_assert(!HasSubmitBackgroundJobMethod<RenderThreadSystem>);
        static_assert(!HasAsyncCompletionsMethod<RenderThreadSystem>);
        static_assert(!HasInFlightBackgroundJobsMethod<RenderThreadSystem>);
        static_assert(!HasGetBackgroundWorkerContextMethod<RenderThreadSystem>);
        static_assert(!HasBackgroundWorkersField<RenderThreadSystemInit>);
        static_assert(!HasAsyncJobDoneBit<CoordinatorWakeBit>);

        // --- Single-path RenderResourceManager & ResidencyState ---
        static_assert(!HasRequestTextureLoad<RenderResourceManager>);
        static_assert(!HasRequestTextureHotReload<RenderResourceManager>);
        static_assert(!HasRequestMeshLoad<RenderResourceManager>);
        static_assert(!HasRequestMeshHotReload<RenderResourceManager>);
        static_assert(!HasRequestMaterialInstancePack<RenderResourceManager>);
        static_assert(!HasApplyMaterialInstanceBlob<RenderResourceManager>);
        static_assert(!HasAddTextureRef<RenderResourceManager>);
        static_assert(!HasReleaseTextureRef<RenderResourceManager>);
        static_assert(!HasAddMeshRef<RenderResourceManager>);
        static_assert(!HasReleaseMeshRef<RenderResourceManager>);
        static_assert(!HasEvictOverBudget<RenderResourceManager>);
        static_assert(!HasInLruField<TextureResourceSlot>);
        static_assert(!HasInLruField<MeshResourceSlot>);
        static_assert(!HasCreatePersistentBuffer<RenderResourceManager>);
        static_assert(!HasCreatePersistentImage<RenderResourceManager>);
        static_assert(!HasFindResidentMesh<RenderResourceManager>);
        static_assert(!HasFindResidentMaterialKey<RenderResourceManager>);
        static_assert(!HasFindMeshHandleByKey<RenderResourceManager>);
        static_assert(!HasFindMaterialInstanceHandleByKey<RenderResourceManager>);
        static_assert(!HasFindMeshMetadata<RenderResourceManager>);

        static_assert(!HasPartialResidentState<ResidencyState>);
        static_assert(!HasLoadingCpuState<ResidencyState>);
        static_assert(HasEndSentinel<ResidencyState>);
        static_assert(static_cast<uint8_t>(ResidencyState::UNLOADED) < static_cast<uint8_t>(ResidencyState::END));
        static_assert(static_cast<uint8_t>(ResidencyState::UPLOADING) < static_cast<uint8_t>(ResidencyState::END));
        static_assert(static_cast<uint8_t>(ResidencyState::RESIDENT) < static_cast<uint8_t>(ResidencyState::END));
        static_assert(static_cast<uint8_t>(ResidencyState::FAILED) < static_cast<uint8_t>(ResidencyState::END));

        // --- Single-path FrameOrchestrator, handle-only PreparedScene, OnRetired ---
        static_assert(!HasAllowHeadlessEmptySubmit<FrameOrchestratorInit>);
        static_assert(!HasAutoShutdownOnDeviceLost<FrameOrchestratorInit>);
        static_assert(!HasOnEncodeTask<FrameOrchestratorInit>);
        static_assert(!HasOnPrepareTask<FrameOrchestratorInit>);
        static_assert(!HasBackgroundWorkersField<FrameOrchestratorInit>);
        static_assert(!HasRequestCancelPrepare<FrameOrchestrator>);
        static_assert(!HasRegisterSharedViewOutput<FrameOrchestrator>);
        static_assert(!HasUnregisterSharedViewOutput<FrameOrchestrator>);
        static_assert(!HasOrchestratorDeviceLost<OrchestratorState>);
        static_assert(HasEndSentinel<OrchestratorState>);

        static_assert(!HasPreparedResourcesField<PreparedFrame>);
        static_assert(!HasLegacyDrawsField<PreparedViewData>);
        static_assert(!HasLegacyShadowCastersField<PreparedViewData>);
        static_assert(HasPreparedDrawsAndShadows<PreparedViewData>);
        static_assert(sizeof(PreparedDrawItem) == 48u);
        static_assert(std::is_trivially_copyable_v<PreparedDrawItem>);
        static_assert(std::is_trivially_destructible_v<PreparedDrawItem>);
        static_assert(sizeof(SceneDrawPushConstants) == 16u);
        static_assert(std::is_trivially_copyable_v<SceneDrawPushConstants>);

        static_assert(HasOnRetired<IRenderStageContributor>);
        static_assert(!HasOnDeviceReset<IRenderStageContributor>);
        static_assert(HasOnRetired<ISceneRenderExtension>);
        static_assert(!HasOnDeviceReset<ISceneRenderExtension>);
        static_assert(HasOnRetired<IFrameGraphFeature>);
        static_assert(!HasOnDeviceReset<IFrameGraphFeature>);

        static_assert(!HasAddImage<FrameComposer>);
        static_assert(!HasAddSharedViewOutput<FrameComposer>);
        static_assert(!HasCustomPass<FrameComposer>);
        static_assert(!HasCustomPass<FrameGraphDeclarations>);
        static_assert(!HasAttachDetach<IFrameContext>);
        static_assert(!HasExecuteFrame<IFrameContext>);
        static_assert(std::variant_size_v<FrameSubmitResult> == 2u);
        static_assert(std::is_same_v<FrameSubmitResult, std::variant<SubmissionRejected, SubmissionAccepted>>);
        static_assert(!HasSubmitUploadBatch<IRenderBackend>);
        static_assert(!HasSetUploadCompletionNotify<IRenderBackend>);
        static_assert(!HasCreateSharedResources<IRenderBackend>);

        // Deterministic test fixtures and helpers.

        Uuid MakeTestUuid(uint64_t lo, uint64_t hi = 1u) noexcept
        {
            Uuid id{};
            id.word[0] = lo;
            id.word[1] = hi;
            return id;
        }

        MeshGeometryData MakeTriangleMesh(float scale = 0.25f, float zOffset = 0.5f)
        {
            const std::array<Vector3, 3> positions = {
                Vector3{-scale, -scale, zOffset},
                Vector3{scale, -scale, zOffset},
                Vector3{0.f, scale, zOffset},
            };
            const std::array<Vector3, 3> normals = {
                Vector3{0.f, 0.f, 1.f},
                Vector3{0.f, 0.f, 1.f},
                Vector3{0.f, 0.f, 1.f},
            };
            const std::array<Vector2, 3> uvs = {
                Vector2{0.f, 0.f},
                Vector2{1.f, 0.f},
                Vector2{0.5f, 1.f},
            };
            const std::array<uint32_t, 3> indices = {0u, 1u, 2u};
            auto                          built   = MeshBuilder{}
                                                        .SetPositions(positions)
                                                        .SetNormals(normals)
                                                        .SetUV0(uvs)
                                                        .SetIndices(indices)
                                                        .AddSubMesh(0u, 3u, 0u, 0u)
                                                        .Build();
            EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
            if (auto *geo = std::get_if<MeshGeometryData>(&built)) {
                return std::move(*geo);
            }
            return {};
        }

        DecodedTextureData MakeRgbaTexture(uint32_t width, uint32_t height, uint32_t mipLevels, uint8_t fillByte, bool registerBindless = true)
        {
            DecodedTextureData tex;
            tex.desc.imageType   = ImageType::IMAGE_2D;
            tex.desc.format      = PixelFormat::RGBA8_UNORM;
            tex.desc.extent      = Extent3D{width, height, 1u};
            tex.desc.mipLevels   = mipLevels;
            tex.desc.arrayLayers = 1u;
            tex.desc.samples     = SampleCount::X1;
            tex.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC;
            tex.desc.memory      = MemoryType::GPU_ONLY;
            tex.registerBindless = registerBindless;

            tex.mips.reserve(mipLevels);
            for (uint32_t mip = 0; mip < mipLevels; ++mip) {
                const uint32_t w = std::max(1u, width >> mip);
                const uint32_t h = std::max(1u, height >> mip);
                DecodedImageMip level;
                level.mipLevel   = mip;
                level.arrayLayer = 0u;
                level.extent     = Extent3D{w, h, 1u};
                level.rowPitch   = w * 4u;
                level.bytes.assign(static_cast<size_t>(w) * h * 4u, static_cast<uint8_t>(fillByte + mip));
                tex.mips.push_back(std::move(level));
            }
            return tex;
        }

        std::vector<uint8_t> MakeMinimalSpirvHeader()
        {
            return {
                0x03u, 0x02u, 0x23u, 0x07u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
                0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            };
        }

        RenderTechniqueData MakeMinimalShaderTechnique(bool includeSet2Material)
        {
            ShaderStageArtifact vsArt;
            vsArt.identity.sourcePath  = "test/simplify_renderer_contract.slang";
            vsArt.identity.sourceEntry = "vsMain";
            vsArt.identity.nativeEntry = "vsMain";
            vsArt.identity.stage       = ShaderStageFlagBit::VS;
            vsArt.identity.sourceHash  = includeSet2Material ? 0x1001ull : 0x2001ull;
            vsArt.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
            vsArt.identity.producer    = ShaderProducerIdentity{
                   .compiler          = "slang",
                   .version           = "1.0",
                   .adapterVersion    = 1u,
                   .reflectionVersion = ShaderReflection::kProtocolVersion,
                   .configuration     = 1u,
            };
            vsArt.data = MakeMinimalSpirvHeader();

            vsArt.reflection.protocolVersion = ShaderReflection::kProtocolVersion;
            vsArt.reflection.kind            = ShaderReflectionKind::STAGE;
            vsArt.reflection.bindingModel    = ShaderBindingModel::VULKAN_DESCRIPTORS;
            vsArt.reflection.usage           = ShaderUsageAnalysis::EXACT;
            vsArt.reflection.stages          = ShaderStageFlagBit::VS;
            vsArt.reflection.complete        = true;
            vsArt.reflection.vertexInputs    = {
                ShaderVertexInput{"POSITION", 0u, 0u, ShaderScalarType::FLOAT, 3u},
                ShaderVertexInput{"NORMAL", 0u, 1u, ShaderScalarType::FLOAT, 3u},
                ShaderVertexInput{"TEXCOORD", 0u, 2u, ShaderScalarType::FLOAT, 2u},
            };

            ShaderStageArtifact fsArt;
            fsArt.identity.sourcePath  = "test/simplify_renderer_contract.slang";
            fsArt.identity.sourceEntry = "fsMain";
            fsArt.identity.nativeEntry = "fsMain";
            fsArt.identity.stage       = ShaderStageFlagBit::FS;
            fsArt.identity.sourceHash  = includeSet2Material ? 0x1002ull : 0x2002ull;
            fsArt.identity.environment = DefaultShaderEnvironment(ShaderTarget::SPIRV, CurrentShaderPlatform());
            fsArt.identity.producer    = vsArt.identity.producer;
            fsArt.data                 = MakeMinimalSpirvHeader();

            fsArt.reflection.protocolVersion = ShaderReflection::kProtocolVersion;
            fsArt.reflection.kind            = ShaderReflectionKind::STAGE;
            fsArt.reflection.bindingModel    = ShaderBindingModel::VULKAN_DESCRIPTORS;
            fsArt.reflection.usage           = ShaderUsageAnalysis::EXACT;
            fsArt.reflection.stages          = ShaderStageFlagBit::FS;
            fsArt.reflection.complete        = true;

            if (includeSet2Material) {
                ShaderResource ubo;
                ubo.name             = "MaterialParams";
                ubo.type             = ShaderResourceType::UNIFORM_BUFFER;
                ubo.set              = 2u;
                ubo.binding          = 0u;
                ubo.count            = 1u;
                ubo.access           = ShaderResourceAccess::READ_ONLY;
                ubo.stages           = ShaderStageFlagBit::FS;
                ubo.declarationOwner = "Material";

                ShaderResource albedoTex;
                albedoTex.name             = "uAlbedoTex";
                albedoTex.type             = ShaderResourceType::SAMPLED_IMAGE;
                albedoTex.set              = 2u;
                albedoTex.binding          = 1u;
                albedoTex.count            = 1u;
                albedoTex.texture          = ShaderTextureType{ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4u, false, false};
                albedoTex.access           = ShaderResourceAccess::READ_ONLY;
                albedoTex.stages           = ShaderStageFlagBit::FS;
                albedoTex.declarationOwner = "Material";

                ShaderResource albedoSampler;
                albedoSampler.name             = "uAlbedoSampler";
                albedoSampler.type             = ShaderResourceType::SAMPLER;
                albedoSampler.set              = 2u;
                albedoSampler.binding          = 2u;
                albedoSampler.count            = 1u;
                albedoSampler.sampler          = ShaderSamplerType::REGULAR;
                albedoSampler.access           = ShaderResourceAccess::READ_ONLY;
                albedoSampler.stages           = ShaderStageFlagBit::FS;
                albedoSampler.declarationOwner = "Material";

                fsArt.reflection.resources    = {ubo, albedoTex, albedoSampler};
                fsArt.reflection.declarations = fsArt.reflection.resources;

                ShaderBlockLayout block;
                block.name       = "MaterialParams";
                block.structName = "MaterialParams";
                block.set        = 2u;
                block.binding    = 0u;
                block.size       = 32u;
                block.alignment  = 16u;

                ShaderBlockMember roughness;
                roughness.name        = "uRoughness";
                roughness.offset      = 0u;
                roughness.size        = 4u;
                roughness.scalarType  = ShaderScalarType::FLOAT;
                roughness.kind        = ShaderTypeKind::SCALAR;
                roughness.rows        = 1u;
                roughness.cols        = 1u;
                roughness.alignment   = 4u;
                roughness.scalarBytes = 4u;

                ShaderBlockMember tint;
                tint.name        = "uTint";
                tint.offset      = 16u;
                tint.size        = 16u;
                tint.scalarType  = ShaderScalarType::FLOAT;
                tint.kind        = ShaderTypeKind::VECTOR;
                tint.rows        = 1u;
                tint.cols        = 4u;
                tint.alignment   = 16u;
                tint.scalarBytes = 4u;

                block.members                   = {roughness, tint};
                fsArt.reflection.blocks         = {block};
                fsArt.reflection.declaredBlocks = {block};

                fsArt.reflection.nativeBindings = {
                    ShaderNativeBinding{2u, 0u, ShaderStageFlagBit::FS, 0u, ShaderNativeCategory::DESCRIPTOR, 2u, 1u},
                    ShaderNativeBinding{2u, 1u, ShaderStageFlagBit::FS, 1u, ShaderNativeCategory::DESCRIPTOR, 2u, 1u},
                    ShaderNativeBinding{2u, 2u, ShaderStageFlagBit::FS, 2u, ShaderNativeCategory::DESCRIPTOR, 2u, 1u},
                };
            }

            std::string err;
            EXPECT_TRUE(SealShaderArtifact(vsArt, err)) << err;
            EXPECT_TRUE(SealShaderArtifact(fsArt, err)) << err;

            RenderTechniqueData tech;
            tech.backend                 = API::VULKAN;
            tech.vertex                  = std::make_shared<ShaderStageArtifact>(std::move(vsArt));
            tech.fragment                = std::make_shared<ShaderStageArtifact>(std::move(fsArt));
            tech.reflection.kind         = ShaderReflectionKind::PROGRAM;
            tech.reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            tech.reflection.usage        = ShaderUsageAnalysis::EXACT;
            tech.reflection.complete     = true;
            EXPECT_TRUE(MergeShaderReflections(tech.vertex->reflection, tech.reflection, err)) << err;
            EXPECT_TRUE(MergeShaderReflections(tech.fragment->reflection, tech.reflection, err)) << err;
            return tech;
        }

        std::shared_ptr<RenderMaterialData> MakeTestMaterialData(std::optional<RenderResourceKey> boundAlbedoKey = std::nullopt)
        {
            auto                data = std::make_shared<RenderMaterialData>();
            RenderTechniqueData tech = MakeMinimalShaderTechnique(true);

            std::string err;
            EXPECT_TRUE(BuildMaterialSchema(tech.reflection, tech.variantSchema, data->schema, err)) << err;

            RenderMaterialTechnique entry;
            entry.tag            = Name("opaque");
            entry.program        = std::move(tech);
            entry.parameters.set = 2u;
            if (boundAlbedoKey.has_value()) {
                entry.parameters.images.push_back(RenderMaterialImage{Name("uAlbedoTex"), *boundAlbedoKey});
            }
            entry.parameters.samplers.push_back(RenderMaterialSampler{Name("uAlbedoSampler"), Sampler::Descriptor{}});
            data->techniques.push_back(std::move(entry));
            return data;
        }

        std::shared_ptr<CpuPickableGeometry> MakePickableTriangle(float scale)
        {
            auto geo       = std::make_shared<CpuPickableGeometry>();
            geo->positions = {Vector3{0.f, 0.f, 0.f}, Vector3{scale, 0.f, 0.f}, Vector3{0.f, scale, 0.f}};
            geo->indices   = {0u, 1u, 2u};
            geo->subMeshes = {CpuSubMeshRange{0u, 3u, 0u, 0u}};
            geo->bounds    = AABB{Vector3{0.f, 0.f, 0.f}, Vector3{scale, scale, 0.f}};
            return geo;
        }

        void ExpectZeroLiveBackendResources(const MockRenderBackend &backend)
        {
            const auto live = backend.GetLiveResourceCounts();
            EXPECT_EQ(live.buffers, 0u);
            EXPECT_EQ(live.images, 0u);
            EXPECT_EQ(live.samplers, 0u);
            EXPECT_EQ(live.shaders, 0u);
            EXPECT_EQ(live.surfaces, 0u);
            EXPECT_EQ(live.bindless, 0u);
            EXPECT_EQ(backend.GetActiveFrameContextCount(), 0u);
        }

        template <class Predicate>
        bool DrainEventsUntil(FrameOrchestrator        &orchestrator,
                              std::vector<RendererEvent> &collected,
                              Predicate                &&predicate,
                              std::chrono::milliseconds  timeout = std::chrono::milliseconds(5000))
        {
            const auto                   deadline = std::chrono::steady_clock::now() + timeout;
            std::array<RendererEvent, 32> batch;
            while (std::chrono::steady_clock::now() < deadline) {
                const size_t count = orchestrator.PollEvents(batch);
                for (size_t i = 0; i < count; ++i) {
                    collected.push_back(std::move(batch[i]));
                }
                if (predicate(collected)) {
                    return true;
                }
                if (count == 0u) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            const size_t finalCount = orchestrator.PollEvents(batch);
            for (size_t i = 0; i < finalCount; ++i) {
                collected.push_back(std::move(batch[i]));
            }
            return predicate(collected);
        }

        bool HasFrameCompleted(const std::vector<RendererEvent> &events, uint64_t seq)
        {
            for (const auto &ev : events) {
                if (const auto *done = std::get_if<FrameCompleted>(&ev)) {
                    if (done->sequence == seq) {
                        return true;
                    }
                }
            }
            return false;
        }

        bool HasPacketApplied(const std::vector<RendererEvent> &events, uint64_t seq)
        {
            for (const auto &ev : events) {
                if (const auto *applied = std::get_if<PacketApplied>(&ev)) {
                    if (applied->sequence == seq) {
                        return true;
                    }
                }
            }
            return false;
        }

        bool HasRendererFailure(const std::vector<RendererEvent> &events, uint64_t seq)
        {
            for (const auto &ev : events) {
                if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                    if (fail->packetSequence == seq) {
                        return true;
                    }
                }
            }
            return false;
        }

        bool HasRendererStopped(const std::vector<RendererEvent> &events)
        {
            for (const auto &ev : events) {
                if (std::holds_alternative<RendererStopped>(ev)) {
                    return true;
                }
            }
            return false;
        }

        // Minimal stage contributor verifying OnRetired-only contract without OnDeviceReset.
        class DummyStageContributor final : public IRenderStageContributor {
        public:
            Name GetName() const override
            {
                return Name("DummyStageContributor");
            }
            RenderStageMask GetStageMask() const override
            {
                return StageBit(RenderStage::OPAQUE) | StageBit(RenderStage::POST_PROCESS);
            }
            std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
            {
                return std::nullopt;
            }
            FrameOperationResult
            OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
            {
                return FrameOperationComplete{};
            }
            void OnRetired() override
            {
                retiredCount.fetch_add(1u, std::memory_order_relaxed);
            }

            std::atomic<uint32_t> retiredCount{0u};
        };

        // Real IFrameGraphFeature driving ClearImagePass, persistent resources, PreparedScene inspection,
        // and intra-frame ResolveViewOutput in FrameOrchestrator's single production path.
        class ContractClearFeature final : public IFrameGraphFeature {
        public:
            struct ObservedFrame {
                uint64_t                      sequence        = 0;
                uint32_t                      viewCount       = 0;
                uint32_t                      preparedDraws   = 0;
                uint32_t                      preparedShadows = 0;
                MeshResHandle                 firstDrawMesh;
                MaterialInstanceResHandle     firstDrawMaterial;
                bool                          resolvedIntraFrameOutput = false;
                bool                          rejectedBadRevision      = false;
                bool                          rejectedUnknownViewport  = false;
                std::optional<GraphImageHandle> resolvedHandle;
            };

            explicit ContractClearFeature(Name featureName) : name(featureName) {}

            Name GetName() const override
            {
                return name;
            }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &ctx, const FrameExtensionPayload &) override
            {
                ObservedFrame obs;
                const auto   &inputs = ctx.GetInputs();
                if (inputs.prepared) {
                    obs.sequence  = inputs.prepared->packetSequence;
                    obs.viewCount = static_cast<uint32_t>(inputs.prepared->views.size());
                    for (const auto &view : inputs.prepared->views) {
                        obs.preparedDraws += static_cast<uint32_t>(view.preparedDraws.size());
                        obs.preparedShadows += static_cast<uint32_t>(view.preparedShadowCasters.size());
                        if (!obs.firstDrawMesh.IsValid() && !view.preparedDraws.empty()) {
                            obs.firstDrawMesh     = view.preparedDraws.front().mesh;
                            obs.firstDrawMaterial = view.preparedDraws.front().material;
                        }
                    }
                }

                if (createPersistentOnFirstFrame && !persistentImage.IsValid()) {
                    Image::Descriptor imgDesc;
                    imgDesc.imageType   = ImageType::IMAGE_2D;
                    imgDesc.format      = PixelFormat::RGBA8_UNORM;
                    imgDesc.extent      = Extent3D{8u, 8u, 1u};
                    imgDesc.mipLevels   = 1u;
                    imgDesc.arrayLayers = 1u;
                    imgDesc.samples     = SampleCount::X1;
                    imgDesc.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                    imgDesc.memory      = MemoryType::GPU_ONLY;
                    auto imgRes         = ctx.CreatePersistentImage(imgDesc);
                    if (const auto *err = std::get_if<FrameError>(&imgRes)) {
                        return *err;
                    }
                    persistentImage = std::get<FramePersistentImage>(std::move(imgRes));

                    Buffer::Descriptor bufDesc;
                    bufDesc.size   = 256u;
                    bufDesc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
                    bufDesc.memory = MemoryType::GPU_ONLY;
                    auto bufRes    = ctx.CreatePersistentBuffer(bufDesc);
                    if (const auto *err = std::get_if<FrameError>(&bufRes)) {
                        return *err;
                    }
                    persistentBuffer = std::get<FramePersistentBuffer>(std::move(bufRes));
                }

                if (createShaderOnFirstFrame && !ownedShader.IsValid()) {
                    auto shaderRes = ctx.CreateShader(MakeMinimalShaderTechnique(false));
                    if (const auto *err = std::get_if<FrameError>(&shaderRes)) {
                        return *err;
                    }
                    ownedShader = std::get<ShaderHandle>(shaderRes);
                }

                if (persistentImage.IsValid()) {
                    auto importedImg = ctx.ImportPersistentImage(persistentImage, ImageLayout::SHADER_READ_ONLY);
                    if (const auto *err = std::get_if<FrameError>(&importedImg)) {
                        return *err;
                    }
                    const auto imgHandle = std::get<FrameImportedImage>(importedImg).image;
                    ClearImagePass clearPersistent;
                    clearPersistent.image        = imgHandle;
                    clearPersistent.color        = ClearValue(0.1f, 0.2f, 0.3f, 1.0f);
                    clearPersistent.sideEffect   = true;
                    clearPersistent.profileLabel = "ClearPersistent";
                    if (auto clearRes = ctx.ClearImage(std::move(clearPersistent)); std::holds_alternative<FrameError>(clearRes)) {
                        return clearRes;
                    }
                }

                if (persistentBuffer.IsValid()) {
                    auto importedBuf = ctx.ImportPersistentBuffer(persistentBuffer, CopyBufferState::SHADER_READ);
                    if (const auto *err = std::get_if<FrameError>(&importedBuf)) {
                        return *err;
                    }
                }

                if (resolveSourceViewport.IsValid()) {
                    const auto srcTarget = ctx.GetOutput(resolveSourceViewport);
                    if (srcTarget.has_value()) {
                        const auto resolved = ctx.ResolveViewOutput(ViewOutputRef{resolveSourceViewport, srcTarget->revision});
                        obs.resolvedIntraFrameOutput = resolved.has_value() && resolved->graph == ctx.GetGraphId();
                        obs.resolvedHandle           = resolved;

                        const auto badRev = ctx.ResolveViewOutput(ViewOutputRef{resolveSourceViewport, srcTarget->revision + 999u});
                        obs.rejectedBadRevision = !badRev.has_value();

                        const auto unknownVp = ctx.ResolveViewOutput(ViewOutputRef{ViewportId{9999u, 1u}, 0u});
                        obs.rejectedUnknownViewport = !unknownVp.has_value();
                    }
                }

                const auto clearAndExport = [&](ViewportId vp) -> FrameOperationResult {
                    const auto target = ctx.GetOutput(vp);
                    if (!target.has_value()) {
                        return FrameOperationComplete{};
                    }
                    ClearImagePass pass;
                    pass.image        = target->color;
                    pass.range        = ImageSubRange{0u, 1u, 0u, 1u};
                    pass.color        = ClearValue(0.25f, 0.5f, 0.75f, 1.0f);
                    pass.profileLabel = "ContractClear";
                    if (auto res = ctx.ClearImage(std::move(pass)); std::holds_alternative<FrameError>(res)) {
                        return res;
                    }
                    return ctx.Export(target->color);
                };

                if (targetViewport.IsValid()) {
                    if (auto res = clearAndExport(targetViewport); std::holds_alternative<FrameError>(res)) {
                        return res;
                    }
                } else {
                    for (const auto &out : inputs.outputs) {
                        if (auto res = clearAndExport(out.viewport); std::holds_alternative<FrameError>(res)) {
                            return res;
                        }
                    }
                }

                {
                    std::lock_guard lock(mutex);
                    observedFrames.push_back(obs);
                }
                buildCount.fetch_add(1u, std::memory_order_relaxed);
                return FrameOperationComplete{};
            }

            void OnFrameSubmitted(uint64_t) override
            {
                submittedCount.fetch_add(1u, std::memory_order_relaxed);
            }

            void OnRetired() override
            {
                if (!leakPersistentPastRetire) {
                    persistentImage  = {};
                    persistentBuffer = {};
                }
                ownedShader = {};
                retiredCount.fetch_add(1u, std::memory_order_relaxed);
            }

            std::vector<ObservedFrame> SnapshotObserved() const
            {
                std::lock_guard lock(mutex);
                return observedFrames;
            }

            Name                  name;
            ViewportId            targetViewport;
            ViewportId            resolveSourceViewport;
            bool                  createPersistentOnFirstFrame = false;
            bool                  createShaderOnFirstFrame     = false;
            bool                  leakPersistentPastRetire     = false;
            FramePersistentImage  persistentImage;
            FramePersistentBuffer persistentBuffer;
            ShaderHandle          ownedShader;
            std::atomic<uint32_t> buildCount{0u};
            std::atomic<uint32_t> submittedCount{0u};
            std::atomic<uint32_t> retiredCount{0u};

        private:
            mutable std::mutex         mutex;
            std::vector<ObservedFrame> observedFrames;
        };

        // Suite 1: Compile-Time Contract Verification.

        TEST(SimplifyRendererCompileTimeContract, PreservedTypesAndStageContributorRuntimeContract)
        {
            RendererInfo info;
            EXPECT_EQ(info.backend, API::DEFAULT);
            EXPECT_EQ(info.inflightFrames, 2u);

            RenderResourceKey key;
            key.product      = MakeTestUuid(42u);
            key.revision     = 3u;
            key.usageVariant = 7u;
            EXPECT_EQ(key.revision, 3u);
            EXPECT_EQ(key.usageVariant, 7u);

            // Exclusive END sentinel for 11-stage RenderStage contract.
            EXPECT_EQ(static_cast<uint8_t>(RenderStage::END), 11u);
            EXPECT_EQ(StageBit(RenderStage::END), 0u);
            EXPECT_FALSE(HasStage(~RenderStageMask{0u}, RenderStage::END));

            DummyStageContributor    contributor;
            IRenderStageContributor *base = &contributor;
            EXPECT_TRUE(HasStage(base->GetStageMask(), RenderStage::OPAQUE));
            EXPECT_TRUE(HasStage(base->GetStageMask(), RenderStage::POST_PROCESS));
            EXPECT_FALSE(HasStage(base->GetStageMask(), RenderStage::SHADOW));
            base->OnRetired();
            EXPECT_EQ(contributor.retiredCount.load(), 1u);
        }

        // Suite 2: RenderThreadSystem (two-thread-domain, zero background threads).

        TEST(SimplifyRenderThreadSystemBlindTest, SpawnsOnlyFrameWorkersAndValidatesWorkerContextBounds)
        {
            RenderThreadSystemInit init;
            init.frameWorkers             = 3u;
            init.prepareArenaInitialBytes = 16u * 1024u;

            auto created1 = RenderThreadSystem::Create(init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created1));
            auto &ts1 = *std::get<std::unique_ptr<RenderThreadSystem>>(created1);

            EXPECT_EQ(ts1.FrameWorkerCount(), 3u);
            ASSERT_NE(ts1.FrameWorkerPool(), nullptr);
            EXPECT_EQ(&ts1.FramePool(), &ts1.FrameWorkerPool()->Get());
            EXPECT_EQ(ts1.FrameWorkerPool()->GetWorkerCount(), 3u);
            EXPECT_GT(ts1.PoolGeneration(), 0u);
            EXPECT_EQ(ts1.FrameWorkerPool()->GetGeneration(), ts1.PoolGeneration());

            for (uint32_t i = 0; i < 3u; ++i) {
                const auto *ctx = ts1.GetFrameWorkerContext(i);
                ASSERT_NE(ctx, nullptr);
                EXPECT_EQ(ctx->workerIndex, i);
                EXPECT_EQ(ctx->poolGeneration, ts1.PoolGeneration());
            }
            EXPECT_EQ(ts1.GetFrameWorkerContext(3u), nullptr);
            EXPECT_EQ(ts1.GetFrameWorkerContext(UINT32_MAX), nullptr);

            const uint64_t gen1 = ts1.PoolGeneration();
            ts1.Shutdown();
            ts1.Shutdown(); // Idempotent shutdown.

            // Default frameWorkers=0 selects >= 1 worker with strictly monotonic poolGeneration.
            RenderThreadSystemInit defaultInit;
            defaultInit.frameWorkers = 0u;
            auto created2            = RenderThreadSystem::Create(defaultInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created2));
            auto &ts2 = *std::get<std::unique_ptr<RenderThreadSystem>>(created2);
            EXPECT_GE(ts2.FrameWorkerCount(), 1u);
            EXPECT_GT(ts2.PoolGeneration(), gen1);
            ts2.Shutdown();
        }

        TEST(SimplifyRenderThreadSystemBlindTest, DoubleBufferedPrepareArenasResetIndependentlyByParity)
        {
            RenderThreadSystemInit init;
            init.frameWorkers             = 2u;
            init.prepareArenaInitialBytes = 8u * 1024u;

            auto created = RenderThreadSystem::Create(init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created));
            auto &ts = *std::get<std::unique_ptr<RenderThreadSystem>>(created);

            for (uint32_t i = 0; i < ts.FrameWorkerCount(); ++i) {
                auto *ctx = ts.GetFrameWorkerContext(i);
                ASSERT_NE(ctx, nullptr);
                const auto p0 = ctx->PrepareArena(0u).AllocateArray<PreparedDrawItem>(8u);
                const auto p1 = ctx->PrepareArena(1u).AllocateArray<PreparedDrawItem>(12u);
                EXPECT_EQ(p0.size(), 8u);
                EXPECT_EQ(p1.size(), 12u);
                EXPECT_GT(ctx->PrepareArena(0u).BytesUsed(), 0u);
                EXPECT_GT(ctx->PrepareArena(1u).BytesUsed(), 0u);
            }

            ts.ResetPrepareArena(0u);
            for (uint32_t i = 0; i < ts.FrameWorkerCount(); ++i) {
                auto *ctx = ts.GetFrameWorkerContext(i);
                EXPECT_EQ(ctx->PrepareArena(0u).BytesUsed(), 0u);
                EXPECT_GT(ctx->PrepareArena(1u).BytesUsed(), 0u);
            }

            // Parity wraps modulo 2: resetting 3 clears parity 1 without touching parity 0.
            for (uint32_t i = 0; i < ts.FrameWorkerCount(); ++i) {
                auto *ctx = ts.GetFrameWorkerContext(i);
                EXPECT_NE(ctx->PrepareArena(2u).Allocate(128u, 16u), nullptr);
            }
            ts.ResetPrepareArena(3u);
            for (uint32_t i = 0; i < ts.FrameWorkerCount(); ++i) {
                auto *ctx = ts.GetFrameWorkerContext(i);
                EXPECT_GT(ctx->PrepareArena(0u).BytesUsed(), 0u);
                EXPECT_EQ(ctx->PrepareArena(1u).BytesUsed(), 0u);
            }

            ts.Shutdown();
        }

        TEST(SimplifyRenderThreadSystemBlindTest, CoordinatorWakeupZeroIdleWakeupsAndBitCoalescing)
        {
            RenderThreadSystemInit init;
            init.frameWorkers = 1u;
            auto created      = RenderThreadSystem::Create(init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(created));
            auto &ts     = *std::get<std::unique_ptr<RenderThreadSystem>>(created);
            auto &wakeup = ts.Wakeup();

            EXPECT_EQ(wakeup.ConsumePending(), 0u);
            const uint64_t initialWakes = wakeup.WakeCount();
            EXPECT_EQ(wakeup.WaitFor(std::chrono::milliseconds(20)), 0u);
            EXPECT_EQ(wakeup.WakeCount(), initialWakes);

            wakeup.Wake(CoordinatorWakeBit::PACKET_ARRIVED);
            wakeup.WakeMask(CoordinatorWakeBit::PREPARE_DONE | CoordinatorWakeBit::GPU_COMPLETED);
            const uint32_t bits = wakeup.ConsumePending();
            EXPECT_TRUE(HasWakeBit(bits, CoordinatorWakeBit::PACKET_ARRIVED));
            EXPECT_TRUE(HasWakeBit(bits, CoordinatorWakeBit::PREPARE_DONE));
            EXPECT_TRUE(HasWakeBit(bits, CoordinatorWakeBit::GPU_COMPLETED));
            EXPECT_FALSE(HasWakeBit(bits, CoordinatorWakeBit::SHUTDOWN));
            EXPECT_EQ(wakeup.ConsumePending(), 0u);
            EXPECT_GE(wakeup.WakeCount(), initialWakes + 2u);

            std::thread waker([&wakeup]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                wakeup.Wake(CoordinatorWakeBit::ENCODE_DONE);
            });
            const uint32_t wokenBits = wakeup.WaitFor(std::chrono::milliseconds(1000));
            waker.join();
            EXPECT_TRUE(HasWakeBit(wokenBits, CoordinatorWakeBit::ENCODE_DONE));

            ts.Shutdown();
        }

        TEST(SimplifyRenderThreadSystemBlindTest, ResolveDefaultRendererWorkersBounds)
        {
            EXPECT_EQ(ResolveDefaultRendererWorkers(1u), (std::pair<uint32_t, uint32_t>{1u, 1u}));
            EXPECT_EQ(ResolveDefaultRendererWorkers(2u), (std::pair<uint32_t, uint32_t>{1u, 1u}));
            EXPECT_EQ(ResolveDefaultRendererWorkers(4u), (std::pair<uint32_t, uint32_t>{2u, 2u}));
            EXPECT_EQ(ResolveDefaultRendererWorkers(8u), (std::pair<uint32_t, uint32_t>{2u, 2u}));
            EXPECT_EQ(ResolveDefaultRendererWorkers(16u), (std::pair<uint32_t, uint32_t>{4u, 4u}));
            EXPECT_EQ(ResolveDefaultRendererWorkers(64u), (std::pair<uint32_t, uint32_t>{4u, 4u}));
        }

        // Suite 3: RenderResourceHost and templated RAII proxies.

        TEST(SimplifyRenderResourceHostBlindTest, TemplatedProxyCopyMoveSelfAssignAndDestructorRefcounting)
        {
            const auto host = RenderResourceHost::Create();
            ASSERT_NE(host, nullptr);

            // Default-constructed proxies are invalid and fail closed.
            RenderMesh             emptyMesh;
            RenderTexture          emptyTex;
            RenderMaterial         emptyMat;
            RenderMaterialInstance emptyInst;
            EXPECT_FALSE(emptyMesh.IsValid());
            EXPECT_FALSE(emptyTex.IsValid());
            EXPECT_FALSE(emptyMat.IsValid());
            EXPECT_FALSE(emptyInst.IsValid());
            EXPECT_TRUE(std::holds_alternative<FrameError>(emptyMesh.SubscribeCpuGeometry()));
            EXPECT_TRUE(std::holds_alternative<FrameError>(emptyTex.UpdateSubRegion(TextureSubRegionUpdate{})));
            EXPECT_TRUE(std::holds_alternative<FrameError>(emptyInst.SetFloat(Name("uRoughness"), 0.5f)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(emptyInst.ResetOverride(Name("uRoughness"))));

            auto mesh = host->CreateMesh(MakeTriangleMesh(), MakeTestUuid(101u), 1u);
            auto tex  = host->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x11u), MakeTestUuid(102u), 1u);
            auto mat  = host->CreateMaterial(MakeTestUuid(103u), 1u);
            auto inst = mat.CreateInstance(MakeTestUuid(104u), 1u);

            const auto meshH = mesh.GetHandle();
            const auto texH  = tex.GetHandle();
            const auto matH  = mat.GetHandle();
            const auto instH = inst.GetHandle();

            EXPECT_TRUE(mesh.IsValid());
            EXPECT_TRUE(tex.IsValid());
            EXPECT_TRUE(mat.IsValid());
            EXPECT_TRUE(inst.IsValid());
            EXPECT_EQ(host->GetHostRefCount(meshH), 1u);
            EXPECT_EQ(host->GetHostRefCount(texH), 1u);
            EXPECT_EQ(host->GetHostRefCount(instH), 1u);
            EXPECT_EQ(host->GetHostRefCount(matH), 2u); // Template retained by mat + child inst.

            (void)host->DrainPendingOps();

            // Copy, self-assign, move-construct, move-assign across all 4 templated proxy types.
            {
                RenderMesh meshCopy = mesh;
                EXPECT_EQ(meshCopy, mesh);
                EXPECT_EQ(host->GetHostRefCount(meshH), 2u);
                const auto &meshAlias = meshCopy;
                meshCopy              = meshAlias; // Self copy-assign preserves refcount.
                EXPECT_EQ(host->GetHostRefCount(meshH), 2u);
                RenderMesh meshMoved = std::move(meshCopy);
                EXPECT_FALSE(meshCopy.IsValid());
                EXPECT_TRUE(meshMoved.IsValid());
                EXPECT_EQ(host->GetHostRefCount(meshH), 2u);

                RenderTexture texCopy = tex;
                EXPECT_EQ(host->GetHostRefCount(texH), 2u);
                RenderTexture texMoved = std::move(texCopy);
                EXPECT_FALSE(texCopy.IsValid());
                EXPECT_EQ(host->GetHostRefCount(texH), 2u);

                RenderMaterial matCopy = mat;
                EXPECT_EQ(host->GetHostRefCount(matH), 3u);
                RenderMaterial matMoved = std::move(matCopy);
                EXPECT_FALSE(matCopy.IsValid());
                EXPECT_EQ(host->GetHostRefCount(matH), 3u);

                RenderMaterialInstance instCopy = inst;
                EXPECT_EQ(host->GetHostRefCount(instH), 2u);
                RenderMaterialInstance instMoved = std::move(instCopy);
                EXPECT_FALSE(instCopy.IsValid());
                EXPECT_EQ(host->GetHostRefCount(instH), 2u);
            }

            // Inner scope dropped copies only; refcounts still > 0 so zero RELEASE ops yet.
            EXPECT_EQ(host->GetHostRefCount(meshH), 1u);
            EXPECT_EQ(host->GetHostRefCount(texH), 1u);
            EXPECT_EQ(host->GetHostRefCount(instH), 1u);
            EXPECT_EQ(host->GetHostRefCount(matH), 2u);
            EXPECT_TRUE(host->DrainPendingOps().empty());

            // Overwrite via move-assign releases prior handle immediately.
            auto mesh2       = host->CreateMesh(MakeTriangleMesh(0.5f), MakeTestUuid(105u), 1u);
            const auto mesh2H = mesh2.GetHandle();
            (void)host->DrainPendingOps();
            mesh = std::move(mesh2);
            EXPECT_EQ(host->GetHostRefCount(meshH), 0u);
            EXPECT_EQ(host->GetHostRefCount(mesh2H), 1u);

            // Drop all remaining handles and verify exact release ops.
            mesh = {};
            tex  = {};
            inst = {};
            mat  = {};
            EXPECT_EQ(host->GetHostRefCount(mesh2H), 0u);
            EXPECT_EQ(host->GetHostRefCount(texH), 0u);
            EXPECT_EQ(host->GetHostRefCount(instH), 0u);
            EXPECT_EQ(host->GetHostRefCount(matH), 0u);

            const auto ops = host->DrainPendingOps();
            uint32_t   relMesh = 0, relTex = 0, relInst = 0, relTpl = 0;
            for (const auto &op : ops) {
                if (op.kind == ResourceOpKind::RELEASE_MESH)
                    ++relMesh;
                else if (op.kind == ResourceOpKind::RELEASE_TEXTURE)
                    ++relTex;
                else if (op.kind == ResourceOpKind::RELEASE_MATERIAL_INSTANCE)
                    ++relInst;
                else if (op.kind == ResourceOpKind::RELEASE_MATERIAL_TEMPLATE)
                    ++relTpl;
            }
            EXPECT_EQ(relMesh, 2u);
            EXPECT_EQ(relTex, 1u);
            EXPECT_GE(relInst, 1u);
            EXPECT_EQ(relTpl, 1u);
        }

        TEST(SimplifyRenderResourceHostBlindTest, ChildMaterialInstanceRetainsParentTemplateAndDefaultInstanceIsStable)
        {
            const auto host = RenderResourceHost::Create();
            auto       mat  = host->CreateMaterial(MakeTestUuid(201u), 1u);
            const auto tplH = mat.GetHandle();

            const auto def1 = mat.GetDefaultInstance();
            const auto def2 = mat.GetDefaultInstance();
            EXPECT_TRUE(def1.IsValid());
            EXPECT_EQ(def1, def2);
            EXPECT_EQ(def1.GetTemplateHandle(), tplH);

            auto child = mat.CreateInstance(MakeTestUuid(202u), 1u);
            EXPECT_TRUE(child.IsValid());
            EXPECT_EQ(child.GetTemplateHandle(), tplH);
            EXPECT_NE(child.GetHandle(), def1.GetHandle());
            (void)host->DrainPendingOps();

            // Dropping parent proxy must keep template alive while child instance survives.
            mat = {};
            EXPECT_GE(host->GetHostRefCount(tplH), 1u);
            for (const auto &op : host->DrainPendingOps()) {
                EXPECT_NE(op.kind, ResourceOpKind::RELEASE_MATERIAL_TEMPLATE);
            }

            // Dropping default copies & child finally releases both instance and template.
            child = {};
            const auto releaseOps = host->DrainPendingOps();
            // def1 and def2 still live in this scope; drop them via a sub-scope check below.
            (void)releaseOps;
            {
                auto matB        = host->CreateMaterial(MakeTestUuid(203u), 1u);
                const auto tplBH = matB.GetHandle();
                auto       cB    = matB.CreateInstance(MakeTestUuid(204u), 1u);
                (void)host->DrainPendingOps();
                matB = {};
                EXPECT_EQ(host->GetHostRefCount(tplBH), 1u);
                EXPECT_TRUE(host->DrainPendingOps().empty());
                cB = {};
                EXPECT_EQ(host->GetHostRefCount(tplBH), 0u);
                const auto opsB = host->DrainPendingOps();
                bool       sawInst = false, sawTpl = false;
                for (const auto &op : opsB) {
                    if (op.kind == ResourceOpKind::RELEASE_MATERIAL_INSTANCE)
                        sawInst = true;
                    if (op.kind == ResourceOpKind::RELEASE_MATERIAL_TEMPLATE && op.materialTemplate == tplBH)
                        sawTpl = true;
                }
                EXPECT_TRUE(sawInst);
                EXPECT_TRUE(sawTpl);
            }
        }

        TEST(SimplifyRenderResourceHostBlindTest, CrossHostOperationsFailClosedWithoutMutatingTargetHost)
        {
            const auto hostA = RenderResourceHost::Create();
            const auto hostB = RenderResourceHost::Create();

            auto meshB = hostB->CreateMesh(MakeTriangleMesh(), MakeTestUuid(301u), 1u);
            auto texB  = hostB->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x33u), MakeTestUuid(302u), 1u);
            auto matA  = hostA->CreateMaterial(MakeTestUuid(303u), 1u);
            auto instA = matA.CreateInstance(MakeTestUuid(304u), 1u);
            auto matB  = hostB->CreateMaterial(MakeTestUuid(305u), 1u);
            auto instB = matB.CreateInstance(MakeTestUuid(306u), 1u);
            (void)hostA->DrainPendingOps();
            (void)hostB->DrainPendingOps();

            const auto matData = MakeTestMaterialData();
            EXPECT_TRUE(std::holds_alternative<FrameError>(instA.SetTexture(Name("uAlbedoTex"), texB)));
            EXPECT_FALSE(hostA->CreateMaterialInstanceWithData(matB, matData, MakeTestUuid(307u), 1u, 1u).IsValid());
            EXPECT_TRUE(std::holds_alternative<FrameError>(hostA->HotReloadMesh(meshB, MakeTriangleMesh(0.5f), 2u)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(hostA->HotReloadTexture(texB, MakeRgbaTexture(4u, 4u, 1u, 0x44u), 2u)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(hostA->HotReloadMaterial(matB, matData, 2u)));
            EXPECT_TRUE(std::holds_alternative<FrameError>(hostA->HotReloadMaterialInstance(instB, matData, 2u)));

            EXPECT_TRUE(hostA->DrainPendingOps().empty());
            EXPECT_TRUE(hostB->DrainPendingOps().empty());
        }

        TEST(SimplifyRenderResourceHostBlindTest, MetadataCreationWithoutDeviceEpochAndHotReloadOps)
        {
            const auto host    = RenderResourceHost::Create();
            const auto matData = MakeTestMaterialData();

            const auto mesh = host->CreateMeshWithMetadata(
                MakeTriangleMesh(), MakeTestUuid(401u), 2u, 7u, {10.f, 25.f}, []() { return MakePickableTriangle(1.f); });
            const auto tex  = host->CreateTextureWithMetadata(MakeRgbaTexture(8u, 8u, 2u, 0x22u), MakeTestUuid(402u), 3u, 11u);
            const auto mat  = host->CreateMaterialWithData(matData, MakeTestUuid(403u), 4u, 13u);
            const auto inst = host->CreateMaterialInstanceWithData(mat, matData, MakeTestUuid(404u), 5u, 17u);

            EXPECT_TRUE(mesh.IsValid());
            EXPECT_TRUE(tex.IsValid());
            EXPECT_TRUE(mat.IsValid());
            EXPECT_TRUE(inst.IsValid());

            const auto ops = host->DrainPendingOps();
            ASSERT_GE(ops.size(), 4u);
            EXPECT_TRUE(host->DrainPendingOps().empty());

            bool foundMesh = false, foundTex = false, foundTpl = false, foundInst = false;
            for (const auto &op : ops) {
                if (op.kind == ResourceOpKind::CREATE_MESH && op.mesh == mesh.GetHandle()) {
                    foundMesh = true;
                    EXPECT_EQ(op.assetKey, MakeTestUuid(401u));
                    EXPECT_EQ(op.revision, 2u);
                    EXPECT_EQ(op.usageVariant, 7u);
                    EXPECT_EQ(op.meshLodDistances.size(), 2u);
                    EXPECT_TRUE(static_cast<bool>(op.cpuGeometryLoader));
                } else if (op.kind == ResourceOpKind::CREATE_TEXTURE && op.texture == tex.GetHandle()) {
                    foundTex = true;
                    EXPECT_EQ(op.assetKey, MakeTestUuid(402u));
                    EXPECT_EQ(op.revision, 3u);
                    EXPECT_EQ(op.usageVariant, 11u);
                } else if (op.kind == ResourceOpKind::CREATE_MATERIAL_TEMPLATE && op.materialTemplate == mat.GetHandle()) {
                    foundTpl = true;
                    EXPECT_EQ(op.assetKey, MakeTestUuid(403u));
                    EXPECT_EQ(op.revision, 4u);
                    EXPECT_EQ(op.usageVariant, 13u);
                } else if (op.kind == ResourceOpKind::CREATE_MATERIAL_INSTANCE && op.materialInstance == inst.GetHandle()) {
                    foundInst = true;
                    EXPECT_EQ(op.assetKey, MakeTestUuid(404u));
                    EXPECT_EQ(op.revision, 5u);
                    EXPECT_EQ(op.usageVariant, 17u);
                }
            }
            EXPECT_TRUE(foundMesh);
            EXPECT_TRUE(foundTex);
            EXPECT_TRUE(foundTpl);
            EXPECT_TRUE(foundInst);

            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadMesh(mesh, MakeTriangleMesh(0.5f), 6u)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadTexture(tex, MakeRgbaTexture(8u, 8u, 2u, 0x55u), 7u)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadMaterial(mat, matData, 8u)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(host->HotReloadMaterialInstance(inst, matData, 9u)));

            const auto reloadOps = host->DrainPendingOps();
            ASSERT_EQ(reloadOps.size(), 5u);
            EXPECT_EQ(reloadOps[0].kind, ResourceOpKind::HOT_RELOAD_MESH);
            EXPECT_EQ(reloadOps[0].revision, 6u);
            EXPECT_EQ(reloadOps[1].kind, ResourceOpKind::HOT_RELOAD_TEXTURE);
            EXPECT_EQ(reloadOps[1].revision, 7u);
            EXPECT_EQ(reloadOps[2].kind, ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE);
            EXPECT_EQ(reloadOps[2].revision, 8u);
            EXPECT_EQ(reloadOps[3].kind, ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE);
            EXPECT_EQ(reloadOps[3].revision, 8u);
            EXPECT_TRUE(reloadOps[3].materialInstance.IsValid());
            EXPECT_NE(reloadOps[3].materialInstance, inst.GetHandle());
            EXPECT_EQ(reloadOps[4].kind, ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE);
            EXPECT_EQ(reloadOps[4].revision, 9u);
            EXPECT_EQ(reloadOps[4].materialInstance, inst.GetHandle());
        }

        TEST(SimplifyRenderResourceHostBlindTest, ProxyMutationsUpdateSubRegionOverridesAndCpuGeometryRefcount)
        {
            const auto host = RenderResourceHost::Create();
            auto       mesh = host->CreateMesh(MakeTriangleMesh(), MakeTestUuid(501u), 1u);
            auto       tex  = host->CreateTexture(MakeRgbaTexture(4u, 4u, 2u, 0x10u), MakeTestUuid(502u), 1u);
            auto       mat  = host->CreateMaterial(MakeTestUuid(503u), 1u);
            auto       inst = mat.CreateInstance(MakeTestUuid(504u), 1u);
            (void)host->DrainPendingOps();

            // UpdateSubRegion validation boundaries.
            TextureSubRegionUpdate badNull;
            badNull.extent = Extent3D{2u, 2u, 1u};
            EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(badNull)));

            TextureSubRegionUpdate badOob;
            badOob.offset = Offset3D{3, 3, 0};
            badOob.extent = Extent3D{2u, 2u, 1u};
            badOob.pixels = std::make_shared<std::vector<uint8_t>>(16u, 0xAAu);
            EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(badOob)));

            TextureSubRegionUpdate badMip;
            badMip.extent   = Extent3D{1u, 1u, 1u};
            badMip.mipLevel = 5u;
            badMip.pixels   = std::make_shared<std::vector<uint8_t>>(4u, 0xAAu);
            EXPECT_TRUE(std::holds_alternative<FrameError>(tex.UpdateSubRegion(badMip)));
            EXPECT_TRUE(host->DrainPendingOps().empty());

            TextureSubRegionUpdate validSub;
            validSub.offset   = Offset3D{1, 1, 0};
            validSub.extent   = Extent3D{2u, 2u, 1u};
            validSub.mipLevel = 0u;
            validSub.rowPitch = 8u;
            validSub.pixels   = std::make_shared<std::vector<uint8_t>>(16u, 0xCCu);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(tex.UpdateSubRegion(validSub)));

            // Material overrides.
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("uRoughness"), 0.42f)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetVector(Name("uTint"), Vector4{1.f, 0.5f, 0.25f, 1.f})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetInt(Name("uMode"), 2)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetMatrix(Name("uMat"), RenderIdentityMatrix())));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetTexture(Name("uAlbedoTex"), tex)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.ResetOverride(Name("uRoughness"))));

            const auto mutOps = host->DrainPendingOps();
            ASSERT_EQ(mutOps.size(), 7u);
            EXPECT_EQ(mutOps[0].kind, ResourceOpKind::UPDATE_TEXTURE_SUBREGION);
            EXPECT_EQ(mutOps[5].kind, ResourceOpKind::UPDATE_MATERIAL_OVERRIDE);
            EXPECT_EQ(mutOps[5].overrideTexture, tex.GetHandle());
            EXPECT_EQ(mutOps[6].kind, ResourceOpKind::RESET_MATERIAL_OVERRIDE);
            EXPECT_EQ(mutOps[6].overrideName, Name("uRoughness"));

            // CpuGeometry refcounted subscription + zero-underflow guard.
            EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
            EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 1u);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.SubscribeCpuGeometry()));
            EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 2u);

            const auto published = MakePickableTriangle(2.f);
            host->PublishCpuGeometry(mesh.GetHandle(), published);
            EXPECT_EQ(mesh.GetCpuGeometry().get(), published.get());

            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
            EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 1u);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.UnsubscribeCpuGeometry()));
            EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
            EXPECT_TRUE(std::holds_alternative<FrameError>(mesh.UnsubscribeCpuGeometry()));
            EXPECT_EQ(host->GetCpuGeometrySubscriberCount(mesh.GetHandle()), 0u);
        }

        TEST(SimplifyRenderResourceHostBlindTest, SafeDestructorNoOpAndConcurrentAccessAcrossHostClose)
        {
            auto host = RenderResourceHost::Create();
            auto mesh = host->CreateMesh(MakeTriangleMesh(), MakeTestUuid(601u), 1u);
            auto tex  = host->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x77u), MakeTestUuid(602u), 1u);
            auto mat  = host->CreateMaterial(MakeTestUuid(603u), 1u);
            auto inst = mat.CreateInstance(MakeTestUuid(604u), 1u);

            std::atomic<bool> start{false};
            std::vector<std::thread> workers;
            for (int t = 0; t < 4; ++t) {
                workers.emplace_back([&, t]() {
                    while (!start.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    for (int iter = 0; iter < 64; ++iter) {
                        RenderMesh             mCopy = mesh;
                        RenderTexture          tCopy = tex;
                        RenderMaterial         matCopy = mat;
                        RenderMaterialInstance iCopy = inst;
                        if ((iter + t) % 2 == 0) {
                            (void)iCopy.SetFloat(Name("uRoughness"), 0.5f);
                        }
                    }
                });
            }

            start.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            host->Close();
            for (auto &w : workers) {
                w.join();
            }

            EXPECT_TRUE(host->IsClosed());
            EXPECT_FALSE(host->CreateMesh(MakeTriangleMesh()).IsValid());
            EXPECT_FALSE(host->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x11u)).IsValid());
            EXPECT_FALSE(host->CreateMaterial().IsValid());
            EXPECT_TRUE(std::holds_alternative<FrameError>(inst.SetFloat(Name("uRoughness"), 0.9f)));

            // Proxies surviving past host->Close() AND host.reset() must destroy as safe no-ops.
            host.reset();
            std::thread destructorThread([m = std::move(mesh), t = std::move(tex), mt = std::move(mat), in = std::move(inst)]() mutable {
                in = {};
                mt = {};
                t  = {};
                m  = {};
            });
            destructorThread.join();
        }

        // Suite 4: RenderResourceManager single-path ApplyResourceOps.

        TEST(SimplifyRenderResourceManagerBlindTest, InitialWholeTextureSingleBatchUploadPublishesResidentImmediatelyAndPatchesMaterial)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            // Built-in 1x1 fallback textures are created and valid.
            for (uint8_t k = 0; k < static_cast<uint8_t>(FallbackTextureKind::END); ++k) {
                const auto kind = static_cast<FallbackTextureKind>(k);
                EXPECT_TRUE(rrm.GetFallbackTexture(kind).IsValid());
            }

            const auto matData = MakeTestMaterialData();
            auto       mat     = host->CreateMaterialWithData(matData, MakeTestUuid(1002u), 1u, 1u);
            auto       inst    = host->CreateMaterialInstanceWithData(mat, matData, MakeTestUuid(1003u), 1u, 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));

            const auto *instBefore = rrm.FindMaterialInstanceReadOnly(inst.GetHandle());
            ASSERT_NE(instBefore, nullptr);
            const uint64_t verBeforeTex = instBefore->bindingVersion;

            // Defer uploads after fallback and material setup so we observe immediate RESIDENT while PENDING.
            const size_t baseUploadRecords = backend.GetUploadRecords().size();
            backend.SetAutoCompleteUploads(false);

            auto tex = host->CreateTexture(MakeRgbaTexture(16u, 16u, 5u, 0x40u, true), MakeTestUuid(1001u), 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetTexture(Name("uAlbedoTex"), tex)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            // Whole-texture single-batch upload: 1 SubmitUploads record covering all 5 mips.
            const auto records = backend.GetUploadRecords();
            ASSERT_EQ(records.size(), baseUploadRecords + 1u);
            EXPECT_EQ(records.back().imageCount, 5u);

            const auto *texSlot = rrm.FindTextureReadOnly(tex.GetHandle());
            ASSERT_NE(texSlot, nullptr);
            EXPECT_EQ(texSlot->state, ResidencyState::RESIDENT);
            EXPECT_TRUE(texSlot->gpuImage.IsValid());
            EXPECT_EQ(texSlot->desc.mipLevels, 5u);
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 1u);
            EXPECT_EQ(rrm.ResolveTextureImage(tex.GetHandle()), texSlot->gpuImage);
            EXPECT_EQ(backend.QueryUpload(texSlot->pendingUploadSync), UploadStatus::PENDING);

            const auto *instAfter = rrm.FindMaterialInstanceReadOnly(inst.GetHandle());
            ASSERT_NE(instAfter, nullptr);
            EXPECT_GT(instAfter->bindingVersion, verBeforeTex);

            // Completing the upload keeps residentTextures == 1 without double counting.
            backend.CompleteAll();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));
            EXPECT_EQ(texSlot->state, ResidencyState::RESIDENT);
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 1u);
            EXPECT_FALSE(rrm.HasInflightUploads());

            inst = {};
            mat  = {};
            tex  = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, InitialTextureUploadFailureRollsBackToFailedRevertsMaterialAndDoesNotStallNextUpload)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);
            backend.SetAutoCompleteUploads(false);

            const auto matData = MakeTestMaterialData();
            auto       texA    = host->CreateTexture(MakeRgbaTexture(8u, 8u, 4u, 0x31u, true), MakeTestUuid(1101u), 1u);
            auto       mat     = host->CreateMaterialWithData(matData, MakeTestUuid(1102u), 1u, 1u);
            auto       inst    = host->CreateMaterialInstanceWithData(mat, matData, MakeTestUuid(1103u), 1u, 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetTexture(Name("uAlbedoTex"), texA)));

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *slotA = rrm.FindTextureReadOnly(texA.GetHandle());
            ASSERT_NE(slotA, nullptr);
            ASSERT_EQ(slotA->state, ResidencyState::RESIDENT);
            ASSERT_EQ(rrm.GetTelemetry().residentTextures, 1u);
            ASSERT_TRUE(slotA->pendingUploadSync.IsValid());
            ASSERT_EQ(backend.QueryUpload(slotA->pendingUploadSync), UploadStatus::PENDING);

            const auto *instSlot = rrm.FindMaterialInstanceReadOnly(inst.GetHandle());
            ASSERT_NE(instSlot, nullptr);
            const uint64_t verWhenResident = instSlot->bindingVersion;
            (void)rrm.DrainStateEvents();

            // Fail the initial single-batch upload; RRM must roll back cleanly to FAILED.
            backend.FailUpload(slotA->pendingUploadSync.value);
            ASSERT_EQ(backend.QueryUpload(slotA->pendingUploadSync), UploadStatus::FAILED);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            EXPECT_EQ(slotA->state, ResidencyState::FAILED);
            EXPECT_FALSE(slotA->gpuImage.IsValid());
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 0u);
            EXPECT_EQ(rrm.GetTelemetry().gpuTextureBytes, 0u);
            EXPECT_EQ(rrm.ResolveTextureImage(texA.GetHandle(), FallbackTextureKind::WHITE),
                      rrm.GetFallbackTexture(FallbackTextureKind::WHITE));
            EXPECT_EQ(rrm.ResolveTextureBindlessIndex(texA.GetHandle(), FallbackTextureKind::WHITE),
                      rrm.GetFallbackTextureBindless(FallbackTextureKind::WHITE).index);
            EXPECT_GT(instSlot->bindingVersion, verWhenResident);

            bool sawFailedEvent = false;
            for (const auto &ev : rrm.DrainStateEvents()) {
                if (ev.resource.product == MakeTestUuid(1101u) && ev.state == ResidencyState::FAILED) {
                    sawFailedEvent = true;
                }
            }
            EXPECT_TRUE(sawFailedEvent);

            // Subsequent texture uploads must not stall after a prior FAILED upload.
            auto texB = host->CreateTexture(MakeRgbaTexture(4u, 4u, 3u, 0x52u, true), MakeTestUuid(1104u), 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));
            backend.CompleteAll();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *slotB = rrm.FindTextureReadOnly(texB.GetHandle());
            ASSERT_NE(slotB, nullptr);
            EXPECT_EQ(slotB->state, ResidencyState::RESIDENT);
            EXPECT_TRUE(slotB->gpuImage.IsValid());
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 1u);
            EXPECT_FALSE(rrm.HasInflightUploads());

            texB = {};
            inst = {};
            mat  = {};
            texA = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, HotReloadTexturePreservesPriorWhilePendingAndOnFailureSwapsAtomicallyAndRetiresOnComplete)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            auto tex = host->CreateTexture(MakeRgbaTexture(4u, 4u, 3u, 0x11u, true), MakeTestUuid(1201u), 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *slot = rrm.FindTextureReadOnly(tex.GetHandle());
            ASSERT_NE(slot, nullptr);
            ASSERT_EQ(slot->state, ResidencyState::RESIDENT);
            const ImageHandle origImage = slot->gpuImage;
            ASSERT_TRUE(origImage.IsValid());

            // Pin original texture with an in-flight IFrameContext slot via ResourceLastUse.
            auto ctxRes = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx     = std::get<std::unique_ptr<IFrameContext>>(std::move(ctxRes));
            auto slotRes = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            const auto frameSlot = std::get<BackendFrameSlot>(slotRes);
            rrm.RecordTextureUse(tex.GetHandle(), SyncPoint{ctx->GetTimelineId(), ctx->ExpectedValue(frameSlot)});

            backend.SetAutoCompleteUploads(false);

            // Hot-reload #1: keep prior resident image while PENDING and after FAILED.
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                host->HotReloadTexture(tex, MakeRgbaTexture(8u, 8u, 4u, 0x22u, true), 2u)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
            EXPECT_EQ(slot->gpuImage, origImage);
            EXPECT_EQ(rrm.ResolveTextureImage(tex.GetHandle()), origImage);
            EXPECT_TRUE(rrm.HasInflightUploads());

            const uint64_t failedReloadSyncVal = backend.GetUploadRecords().back().timelineValue;
            backend.FailUpload(failedReloadSyncVal);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
            EXPECT_EQ(slot->gpuImage, origImage);
            EXPECT_EQ(rrm.ResolveTextureImage(tex.GetHandle()), origImage);
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 1u);

            // Hot-reload #2: complete cleanly -> atomic swap, old image deferred by ResourceLastUse.
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                host->HotReloadTexture(tex, MakeRgbaTexture(8u, 8u, 4u, 0x33u, true), 3u)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));
            EXPECT_EQ(slot->gpuImage, origImage); // Still staged while PENDING.

            const uint64_t okReloadSyncVal = backend.GetUploadRecords().back().timelineValue;
            backend.CompleteUploadUpTo(okReloadSyncVal);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            EXPECT_EQ(slot->state, ResidencyState::RESIDENT);
            EXPECT_TRUE(slot->gpuImage.IsValid());
            EXPECT_NE(slot->gpuImage, origImage);
            EXPECT_EQ(slot->revision, 3u);
            EXPECT_EQ(slot->desc.extent.width, 8u);
            EXPECT_EQ(rrm.ResolveTextureImage(tex.GetHandle()), slot->gpuImage);
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 1u);
            EXPECT_GE(rrm.GetTelemetry().hotReloadCount, 1u);

            // Original image must remain live while frameSlot is still active.
            backend.ReclaimRetired();
            const uint32_t imagesWhilePinned = backend.GetLiveResourceCounts().images;
            EXPECT_TRUE(backend.GetImageDesc(origImage).has_value());

            // Discarding the pinning slot advances timeline and retires origImage cleanly.
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(frameSlot)));
            backend.ReclaimRetired();
            EXPECT_LT(backend.GetLiveResourceCounts().images, imagesWhilePinned);
            EXPECT_FALSE(backend.GetImageDesc(origImage).has_value());

            ctx.reset();
            tex = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, RapidConsecutiveHotReloadsConvergeMonotonicallyViaNextQueuedRevision)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            auto tex  = host->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x01u, false), MakeTestUuid(1301u), 1u);
            auto mesh = host->CreateMesh(MakeTriangleMesh(1.0f, 0.f), MakeTestUuid(1302u), 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *meshSlot = rrm.FindMeshReadOnly(mesh.GetHandle());
            ASSERT_NE(meshSlot, nullptr);
            ASSERT_EQ(meshSlot->state, ResidencyState::RESIDENT);
            const uint64_t initialBoundsVersion = meshSlot->boundsVersion;

            backend.SetAutoCompleteUploads(false);

            // Enqueue 5 rapid consecutive updates/reloads before any upload finishes.
            for (uint32_t step = 2u; step <= 6u; ++step) {
                const uint32_t dim = (step == 6u) ? 16u : 8u;
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    host->HotReloadTexture(tex, MakeRgbaTexture(dim, dim, 1u, static_cast<uint8_t>(step * 10u), false), step)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mesh.Update(MakeTriangleMesh(static_cast<float>(step), 0.f))));
            }
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));

            for (int tick = 0; tick < 16; ++tick) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));
                backend.CompleteAll();
                if (!rrm.HasInflightUploads() && rrm.PendingUploadCount() == 0u) {
                    break;
                }
            }
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *texSlot = rrm.FindTextureReadOnly(tex.GetHandle());
            ASSERT_NE(texSlot, nullptr);
            EXPECT_EQ(texSlot->state, ResidencyState::RESIDENT);
            EXPECT_EQ(texSlot->revision, 6u);
            EXPECT_GE(texSlot->nextQueuedRevision, 6u);
            EXPECT_EQ(texSlot->desc.extent.width, 16u);
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 1u);

            EXPECT_EQ(meshSlot->state, ResidencyState::RESIDENT);
            EXPECT_GT(meshSlot->boundsVersion, initialBoundsVersion);
            EXPECT_NEAR(meshSlot->bounds.max.x, 6.0f, 1e-4f);
            EXPECT_GE(meshSlot->nextQueuedRevision, 6u);
            EXPECT_EQ(rrm.GetTelemetry().residentMeshes, 1u);

            mesh = {};
            tex  = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, ApplyResourceOpsIsolatesPerOpErrorsAndPrepareReadScopeBlocksMutations)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            auto tex1  = host->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x11u, false), MakeTestUuid(1401u), 1u);
            auto mesh1 = host->CreateMesh(MakeTriangleMesh(1.f), MakeTestUuid(1402u), 1u);
            auto tex2  = host->CreateTexture(MakeRgbaTexture(4u, 4u, 1u, 0x22u, false), MakeTestUuid(1403u), 1u);

            const auto validOps = host->DrainPendingOps();
            ASSERT_EQ(validOps.size(), 3u);

            // Interleave malformed ops between valid sibling ops.
            std::vector<ResourceOp> mixed;
            mixed.push_back(validOps[0]);

            ResourceOp badTex;
            badTex.kind = ResourceOpKind::CREATE_TEXTURE;
            mixed.push_back(badTex);

            mixed.push_back(validOps[1]);

            ResourceOp badMesh;
            badMesh.kind = ResourceOpKind::CREATE_MESH;
            mixed.push_back(badMesh);

            ResourceOp badOverride;
            badOverride.kind         = ResourceOpKind::UPDATE_MATERIAL_OVERRIDE;
            badOverride.overrideName = Name("uRoughness");
            mixed.push_back(badOverride);

            mixed.push_back(validOps[2]);

            const auto applyRes = rrm.ApplyResourceOps(mixed);
            EXPECT_TRUE(std::holds_alternative<FrameError>(applyRes));

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));
            backend.CompleteAll();
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            // All 3 valid sibling resources must still reach RESIDENT uncorrupted.
            ASSERT_NE(rrm.FindTextureReadOnly(tex1.GetHandle()), nullptr);
            ASSERT_NE(rrm.FindTextureReadOnly(tex2.GetHandle()), nullptr);
            ASSERT_NE(rrm.FindMeshReadOnly(mesh1.GetHandle()), nullptr);
            EXPECT_EQ(rrm.FindTextureReadOnly(tex1.GetHandle())->state, ResidencyState::RESIDENT);
            EXPECT_EQ(rrm.FindTextureReadOnly(tex2.GetHandle())->state, ResidencyState::RESIDENT);
            EXPECT_EQ(rrm.FindMeshReadOnly(mesh1.GetHandle())->state, ResidencyState::RESIDENT);
            EXPECT_EQ(rrm.GetTelemetry().residentTextures, 2u);
            EXPECT_EQ(rrm.GetTelemetry().residentMeshes, 1u);

            // Active Prepare read scope rejects mutations while permitting lock-free concurrent reads.
            rrm.BeginPrepareReadScope();
            EXPECT_TRUE(rrm.IsPrepareReadActive());
            EXPECT_TRUE(std::holds_alternative<FrameError>(rrm.BeginFrameBoundary()));
            EXPECT_TRUE(std::holds_alternative<FrameError>(rrm.ApplyResourceOps(mixed)));

            std::atomic<uint32_t> readOk{0u};
            std::vector<std::thread> readers;
            for (int i = 0; i < 4; ++i) {
                readers.emplace_back([&]() {
                    for (int k = 0; k < 64; ++k) {
                        const auto *t = rrm.FindTextureReadOnly(tex1.GetHandle());
                        const auto *m = rrm.FindMeshReadOnly(mesh1.GetHandle());
                        if (t != nullptr && m != nullptr && rrm.ResolveTextureImage(tex1.GetHandle()).IsValid()) {
                            readOk.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                });
            }
            for (auto &r : readers) {
                r.join();
            }
            EXPECT_EQ(readOk.load(), 256u);
            rrm.EndPrepareReadScope();
            EXPECT_FALSE(rrm.IsPrepareReadActive());

            tex2  = {};
            mesh1 = {};
            tex1  = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, LazySceneGeometryResolverSnapshotCachesByHandleWithoutEmptyAssetKeyCollision)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            std::atomic<uint32_t> loaderCallsA{0u};
            std::atomic<uint32_t> loaderCallsB{0u};

            // Both meshes intentionally have EMPTY assetKey (Uuid{}) to verify handle-primary resolution.
            auto meshA = host->CreateMeshWithMetadata(MakeTriangleMesh(1.f), Uuid{}, 1u, 1u, {}, [&loaderCallsA]() {
                loaderCallsA.fetch_add(1u, std::memory_order_relaxed);
                return MakePickableTriangle(1.f);
            });
            auto meshB = host->CreateMeshWithMetadata(MakeTriangleMesh(5.f), Uuid{}, 1u, 1u, {}, [&loaderCallsB]() {
                loaderCallsB.fetch_add(1u, std::memory_order_relaxed);
                return MakePickableTriangle(5.f);
            });

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            // Snapshot creation must perform zero eager TriangleMesh builds.
            const auto snap1 = rrm.CreateSceneGeometryResolverSnapshot();
            ASSERT_NE(snap1, nullptr);
            EXPECT_EQ(loaderCallsA.load(), 0u);
            EXPECT_EQ(loaderCallsB.load(), 0u);

            std::array<PreparedDrawPacket, 2> packets;
            packets[0].entity     = RenderEntityRef{SceneId{1u, 1u}, RenderEntityId{1u, 1u}};
            packets[0].meshHandle = meshA.GetHandle();
            packets[1].entity     = RenderEntityRef{SceneId{1u, 1u}, RenderEntityId{2u, 1u}};
            packets[1].meshHandle = meshB.GetHandle();

            const auto res1 = snap1->Resolve(packets);
            ASSERT_TRUE(std::holds_alternative<std::vector<ResolvedSceneGeometry>>(res1));
            const auto &vec1 = std::get<std::vector<ResolvedSceneGeometry>>(res1);
            ASSERT_EQ(vec1.size(), 2u);
            ASSERT_NE(vec1[0].geometry, nullptr);
            ASSERT_NE(vec1[1].geometry, nullptr);
            EXPECT_NE(vec1[0].geometry.get(), vec1[1].geometry.get());
            EXPECT_EQ(loaderCallsA.load(), 1u);
            EXPECT_EQ(loaderCallsB.load(), 1u);

            // Second static-scene snapshot must reuse cached TriangleMeshes with zero redundant rebuilds.
            const auto snap2 = rrm.CreateSceneGeometryResolverSnapshot();
            ASSERT_NE(snap2, nullptr);
            const auto res2 = snap2->Resolve(packets);
            ASSERT_TRUE(std::holds_alternative<std::vector<ResolvedSceneGeometry>>(res2));
            const auto &vec2 = std::get<std::vector<ResolvedSceneGeometry>>(res2);
            ASSERT_EQ(vec2.size(), 2u);
            EXPECT_EQ(vec2[0].geometry.get(), vec1[0].geometry.get());
            EXPECT_EQ(vec2[1].geometry.get(), vec1[1].geometry.get());
            EXPECT_EQ(loaderCallsA.load(), 1u);
            EXPECT_EQ(loaderCallsB.load(), 1u);

            // Hot-reloading meshA invalidates only meshA while meshB remains cached.
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                host->HotReloadMesh(meshA, MakeTriangleMesh(9.f), 2u, {}, [&loaderCallsA]() {
                    loaderCallsA.fetch_add(1u, std::memory_order_relaxed);
                    return MakePickableTriangle(9.f);
                })));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto snap3 = rrm.CreateSceneGeometryResolverSnapshot();
            ASSERT_NE(snap3, nullptr);
            const auto res3 = snap3->Resolve(packets);
            ASSERT_TRUE(std::holds_alternative<std::vector<ResolvedSceneGeometry>>(res3));
            const auto &vec3 = std::get<std::vector<ResolvedSceneGeometry>>(res3);
            ASSERT_EQ(vec3.size(), 2u);
            EXPECT_NE(vec3[0].geometry.get(), vec1[0].geometry.get());
            EXPECT_EQ(vec3[1].geometry.get(), vec1[1].geometry.get());
            EXPECT_EQ(loaderCallsA.load(), 2u);
            EXPECT_EQ(loaderCallsB.load(), 1u);

            meshB = {};
            meshA = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, MaterialInstanceCowProtectsInFlightSliceAndNonBindlessTextureRecreateRecovers)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 2u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            const Uuid             sharedTexUuid = MakeTestUuid(1501u);
            const RenderResourceKey sharedTexKey{sharedTexUuid, 1u, 1u};
            const auto             matData = MakeTestMaterialData(sharedTexKey);

            auto tex1 = host->CreateTextureWithMetadata(MakeRgbaTexture(4u, 4u, 1u, 0x55u, false), sharedTexUuid, 1u, 1u);
            auto mat  = host->CreateMaterialWithData(matData, MakeTestUuid(1502u), 1u, 1u);
            auto inst = host->CreateMaterialInstanceWithData(mat, matData, MakeTestUuid(1503u), 1u, 1u);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *instSlot = rrm.FindMaterialInstanceReadOnly(inst.GetHandle());
            ASSERT_NE(instSlot, nullptr);
            ASSERT_EQ(instSlot->state, ResidencyState::RESIDENT);
            ASSERT_TRUE(instSlot->paramSlice.IsValid());
            EXPECT_EQ(instSlot->paramSlice.offset % kMaterialParamSliceAlignment, 0u);
            const MaterialParamSlice origSlice = instSlot->paramSlice;

            // Pin instance param slice with an active IFrameContext slot; live override must use COW.
            auto ctxRes = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto ctx     = std::get<std::unique_ptr<IFrameContext>>(std::move(ctxRes));
            auto slotRes = ctx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            const auto frameSlot = std::get<BackendFrameSlot>(slotRes);
            rrm.RecordMaterialInstanceUse(inst.GetHandle(), SyncPoint{ctx->GetTimelineId(), ctx->ExpectedValue(frameSlot)});

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.SetFloat(Name("uRoughness"), 0.75f)));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            EXPECT_TRUE(instSlot->paramSlice.IsValid());
            EXPECT_NE(instSlot->paramSlice, origSlice);
            EXPECT_EQ(instSlot->paramSlice.offset % kMaterialParamSliceAlignment, 0u);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(inst.ResetOverride(Name("uRoughness"))));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(frameSlot)));
            ctx.reset();
            backend.ReclaimRetired();

            // Non-bindless texture release-and-recreate under the same key recovers subscribed material.
            const uint64_t verBeforeRelease = instSlot->bindingVersion;
            tex1                            = {};
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));
            const uint64_t verAfterRelease = instSlot->bindingVersion;
            EXPECT_GE(verAfterRelease, verBeforeRelease);

            auto tex2 = host->CreateTextureWithMetadata(MakeRgbaTexture(4u, 4u, 1u, 0x88u, false), sharedTexUuid, 1u, 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            const auto *tex2Slot = rrm.FindTextureReadOnly(tex2.GetHandle());
            ASSERT_NE(tex2Slot, nullptr);
            EXPECT_EQ(tex2Slot->state, ResidencyState::RESIDENT);
            EXPECT_GT(instSlot->bindingVersion, verAfterRelease);

            // MaterialBinder rejects static shader-option overrides explicitly.
            MaterialOverrideInput badOpt;
            badOpt.optionOverrides.push_back("USE_FOG=1");
            const auto packRes = MaterialBinder::PackInstance(matData->schema, instSlot->params, badOpt);
            EXPECT_TRUE(std::holds_alternative<FrameError>(packRes));

            tex2 = {};
            inst = {};
            mat  = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyRenderResourceManagerBlindTest, CpuGeometrySubscriptionReleasesByDefaultAndRetainsOnlyWhileSubscribed)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            MockRenderBackend backend(cfg);

            RenderThreadSystemInit tsInit;
            tsInit.frameWorkers = 1u;
            auto tsRes          = RenderThreadSystem::Create(tsInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tsRes));
            auto &threads = *std::get<std::unique_ptr<RenderThreadSystem>>(tsRes);

            auto rrmRes = RenderResourceManager::Create(backend, threads);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(rrmRes));
            auto &rrm = *std::get<std::unique_ptr<RenderResourceManager>>(rrmRes);

            const auto host = RenderResourceHost::Create();
            rrm.SetResourceHost(host);

            auto meshDefault = host->CreateMesh(MakeTriangleMesh(1.f), MakeTestUuid(1601u), 1u);
            auto meshSub     = host->CreateMesh(MakeTriangleMesh(2.f), MakeTestUuid(1602u), 1u);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(meshSub.SubscribeCpuGeometry()));

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.BeginFrameBoundary()));

            EXPECT_EQ(rrm.GetCpuGeometry(meshDefault.GetHandle()), nullptr);
            const auto picked = rrm.GetCpuGeometry(meshSub.GetHandle());
            ASSERT_NE(picked, nullptr);
            EXPECT_EQ(picked->positions.size(), 3u);
            EXPECT_EQ(picked->indices.size(), 3u);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(meshSub.UnsubscribeCpuGeometry()));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm.ApplyResourceOps(host->DrainPendingOps())));
            EXPECT_EQ(rrm.GetCpuGeometry(meshSub.GetHandle()), nullptr);

            meshSub     = {};
            meshDefault = {};
            (void)rrm.ApplyResourceOps(host->DrainPendingOps());
            rrm.Shutdown(true);
            threads.Shutdown();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        // Suite 5: FrameOrchestrator single production path.

        TEST(SimplifyFrameOrchestratorBlindTest, FrameComposerResolveViewOutputIntraFrameContract)
        {
            MockRenderBackend    backend;
            FrameGraphBuilder    builder;
            FrameBuildInputs     inputs;
            FrameComposerScratch scratch;
            FrameComposer        composer(backend, builder, inputs, nullptr, nullptr, nullptr, nullptr, nullptr, &scratch);

            Image::Descriptor imgDesc;
            imgDesc.imageType   = ImageType::IMAGE_2D;
            imgDesc.format      = PixelFormat::RGBA8_UNORM;
            imgDesc.extent      = Extent3D{16u, 16u, 1u};
            imgDesc.mipLevels   = 1u;
            imgDesc.arrayLayers = 1u;
            imgDesc.samples     = SampleCount::X1;
            imgDesc.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            imgDesc.memory      = MemoryType::GPU_ONLY;

            auto sampleableImgRes    = builder.CreateTransient(imgDesc);
            auto nonSampleableImgRes = builder.CreateTransient(imgDesc);
            ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(sampleableImgRes));
            ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(nonSampleableImgRes));

            const ViewportId vpSampleable{1u, 1u};
            const ViewportId vpNonSampleable{2u, 1u};

            FrameRenderTarget targetA;
            targetA.output.viewport = vpSampleable;
            targetA.output.extent   = Extent2D{16u, 16u};
            targetA.output.format   = PixelFormat::RGBA8_UNORM;
            targetA.color           = std::get<GraphImageHandle>(sampleableImgRes);
            targetA.revision        = 7u;

            FrameRenderTarget targetB;
            targetB.output.viewport = vpNonSampleable;
            targetB.output.extent   = Extent2D{16u, 16u};
            targetB.output.format   = PixelFormat::RGBA8_UNORM;
            targetB.color           = std::get<GraphImageHandle>(nonSampleableImgRes);
            targetB.revision        = 3u;

            composer.AddOutput(targetA, true);
            composer.AddOutput(targetB, false);

            // Unexported sampleable output must not resolve until producer exports it.
            EXPECT_FALSE(composer.ResolveViewOutput(ViewOutputRef{vpSampleable, 7u}).has_value());

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(targetA.color)));
            const auto resolvedExact = composer.ResolveViewOutput(ViewOutputRef{vpSampleable, 7u});
            ASSERT_TRUE(resolvedExact.has_value());
            EXPECT_EQ(*resolvedExact, targetA.color);

            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(composer.Export(targetB.color)));
            EXPECT_FALSE(composer.ResolveViewOutput(ViewOutputRef{vpSampleable, 8u}).has_value());
            EXPECT_FALSE(composer.ResolveViewOutput(ViewOutputRef{vpNonSampleable, 3u}).has_value());
            EXPECT_FALSE(composer.ResolveViewOutput(ViewOutputRef{ViewportId{99u, 1u}, 0u}).has_value());

            const auto gotB = composer.GetOutput(vpNonSampleable);
            ASSERT_TRUE(gotB.has_value());
            EXPECT_EQ(gotB->color, targetB.color);
        }

        TEST(SimplifyFrameOrchestratorBlindTest, SingleProductionPathHandleOnlyPreparedSceneIntraFrameResolveAndReadback)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteOnSubmit = true;
            cfg.autoCompleteUploads  = true;
            MockRenderBackend backend(cfg);

            FrameOrchestratorInit init;
            init.inflightFrames    = 2u;
            init.maxPendingPackets = 4u;
            init.frameWorkers      = 2u;
            init.prepareWorkers    = 2u;
            init.encodeWorkers     = 2u;

            auto created = FrameOrchestrator::Create(backend, init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
            auto orchestrator = std::get<std::unique_ptr<FrameOrchestrator>>(std::move(created));
            ASSERT_EQ(orchestrator->GetState(), OrchestratorState::RUNNING);
            ASSERT_NE(orchestrator->GetThreadSystem(), nullptr);
            EXPECT_EQ(orchestrator->GetThreadSystem()->FrameWorkerCount(), 2u);

            const auto host = orchestrator->GetResourceHost();
            ASSERT_NE(host, nullptr);

            const auto matData = MakeTestMaterialData();
            auto       mesh    = host->CreateMesh(MakeTriangleMesh(0.25f, 0.5f), MakeTestUuid(2001u), 1u);
            auto       mat     = host->CreateMaterialWithData(matData, MakeTestUuid(2002u), 1u, 1u);
            auto       inst    = host->CreateMaterialInstanceWithData(mat, matData, MakeTestUuid(2003u), 1u, 1u);

            const SceneId         sceneId{1u, 1u};
            const RenderEntityId  entityId{1u, 1u};
            const ViewId          viewId{1u, 1u};
            const ViewportId      vpProducer{1u, 1u};
            const ViewportId      vpConsumer{2u, 1u};
            const ViewportId      vpNative{3u, 1u};
            const RenderFeatureId featProdId{1u, 1u};
            const RenderFeatureId featConsId{2u, 1u};

            auto prodFeat           = std::make_shared<ContractClearFeature>(Name("ProducerFeature"));
            prodFeat->targetViewport = vpProducer;

            auto consFeat                  = std::make_shared<ContractClearFeature>(Name("ConsumerFeature"));
            consFeat->targetViewport        = vpConsumer;
            consFeat->resolveSourceViewport = vpProducer;

            auto winFeat           = std::make_shared<ContractClearFeature>(Name("WindowFeature"));
            winFeat->targetViewport = vpNative;
            const RenderFeatureId featWinId{3u, 1u};

            // Frame 1: register features, create scene/entity/view/viewports, upload resources.
            {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = 1u;
                pkt->featureCommands.push_back(RegisterRenderFeature{featProdId, prodFeat->GetName(), prodFeat});
                pkt->featureCommands.push_back(RegisterRenderFeature{featConsId, consFeat->GetName(), consFeat});
                pkt->featureCommands.push_back(RegisterRenderFeature{featWinId, winFeat->GetName(), winFeat});

                pkt->commands.push_back(CreateScene{sceneId, SceneDesc{Name("MainScene")}});

                ViewportDesc offDesc;
                offDesc.kind   = ViewportKind::OFFSCREEN;
                offDesc.extent = Extent2D{16u, 16u};
                offDesc.format = PixelFormat::RGBA8_UNORM;
                pkt->commands.push_back(CreateViewport{vpProducer, offDesc});
                pkt->commands.push_back(CreateViewport{vpConsumer, offDesc});

                ViewportDesc winDesc;
                winDesc.kind         = ViewportKind::NATIVE_WINDOW;
                winDesc.extent       = Extent2D{16u, 16u};
                winDesc.format       = PixelFormat::BGRA8_UNORM;
                winDesc.nativeWindow = static_cast<uintptr_t>(0x1000u);
                pkt->commands.push_back(CreateViewport{vpNative, winDesc});

                RenderMeshDesc meshDesc;
                meshDesc.meshHandle     = mesh.GetHandle();
                meshDesc.materialHandle = inst.GetHandle();
                meshDesc.subMesh        = 0u;
                meshDesc.castShadow     = true;
                meshDesc.receiveShadow  = true;

                CreateRenderEntity entCmd;
                entCmd.id   = RenderEntityRef{sceneId, entityId};
                entCmd.mesh = meshDesc;
                pkt->commands.push_back(std::move(entCmd));

                ViewDesc viewDesc;
                viewDesc.scene          = sceneId;
                viewDesc.output         = vpProducer;
                viewDesc.cameraPosition = Vector3{0.f, 0.f, -2.f};
                pkt->commands.push_back(CreateView{viewId, viewDesc});

                pkt->extensions.push_back(FrameExtensionPayload{.feature = prodFeat->GetName(), .outputs = {vpProducer}});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = consFeat->GetName(), .outputs = {vpConsumer}});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = winFeat->GetName(), .outputs = {vpNative}});

                const auto submit = orchestrator->TrySubmit(pkt);
                EXPECT_EQ(submit.status, PacketSubmitStatus::ACCEPTED);
                EXPECT_EQ(pkt, nullptr);
            }

            std::vector<RendererEvent> events;
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasFrameCompleted(ev, 1u); }));
            EXPECT_TRUE(HasPacketApplied(events, 1u));

            // Frame 2: minimize native window to {0, 0}, request offscreen readback, verify handle-only
            // PreparedScene and intra-frame ResolveViewOutput.
            {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = 2u;
                pkt->commands.push_back(ResizeViewport{vpNative, Extent2D{0u, 0u}, 1u});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = prodFeat->GetName(), .outputs = {vpProducer}});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = consFeat->GetName(), .outputs = {vpConsumer}});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = winFeat->GetName(), .outputs = {vpNative}});
                pkt->readbacks.push_back(vpConsumer);

                const auto submit = orchestrator->TrySubmit(pkt);
                EXPECT_EQ(submit.status, PacketSubmitStatus::ACCEPTED);
                EXPECT_EQ(pkt, nullptr);
            }

            // Verify zero-capacity PollEvents consumes nothing, then drain with 1-element partial reads.
            EXPECT_EQ(orchestrator->PollEvents(std::span<RendererEvent>{}), 0u);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
            bool       gotSeq2Complete = false;
            bool       gotReadback     = false;
            while (std::chrono::steady_clock::now() < deadline && (!gotSeq2Complete || !gotReadback)) {
                RendererEvent single;
                const size_t  n = orchestrator->PollEvents(std::span<RendererEvent>(&single, 1u));
                if (n == 1u) {
                    if (const auto *done = std::get_if<FrameCompleted>(&single)) {
                        if (done->sequence == 2u) {
                            gotSeq2Complete = true;
                            EXPECT_GT(done->submissionSerial, 0u);
                            EXPECT_GE(done->telemetry.livePasses, 2u);
                        }
                    } else if (const auto *rb = std::get_if<ViewportReadback>(&single)) {
                        if (rb->sequence == 2u && rb->viewport == vpConsumer) {
                            gotReadback = true;
                            EXPECT_EQ(rb->extent.width, 16u);
                            EXPECT_EQ(rb->extent.height, 16u);
                            EXPECT_EQ(rb->bytes.size(), 16u * 16u * 4u);
                        }
                    }
                    events.push_back(std::move(single));
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            EXPECT_TRUE(gotSeq2Complete);
            EXPECT_TRUE(gotReadback);

            // Inspect consumer feature's observation of handle-only PreparedScene & intra-frame ResolveViewOutput.
            const auto obsList = consFeat->SnapshotObserved();
            ASSERT_GE(obsList.size(), 2u);
            const auto &obs2 = obsList.back();
            EXPECT_EQ(obs2.sequence, 2u);
            EXPECT_EQ(obs2.viewCount, 1u);
            EXPECT_EQ(obs2.preparedDraws, 1u);
            EXPECT_EQ(obs2.preparedShadows, 1u);
            EXPECT_EQ(obs2.firstDrawMesh, mesh.GetHandle());
            EXPECT_EQ(obs2.firstDrawMaterial, inst.GetHandle());
            EXPECT_TRUE(obs2.resolvedIntraFrameOutput);
            EXPECT_TRUE(obs2.rejectedBadRevision);
            EXPECT_TRUE(obs2.rejectedUnknownViewport);

            // Runtime switches and invalid enum boundary rejection.
            EXPECT_TRUE(orchestrator->SetTransientAliasingMode(TransientAliasingMode::OBJECT));
            EXPECT_EQ(orchestrator->GetTransientAliasingMode(), TransientAliasingMode::OBJECT);
            EXPECT_TRUE(orchestrator->SetTransientAliasingMode(TransientAliasingMode::HEAP));
            EXPECT_EQ(orchestrator->GetTransientAliasingMode(), TransientAliasingMode::HEAP);
            EXPECT_FALSE(orchestrator->SetTransientAliasingMode(TransientAliasingMode::END));
            (void)orchestrator->SetGpuProfilingEnabled(true);
            (void)orchestrator->SetGpuProfilingEnabled(false);

            inst = {};
            mat  = {};
            mesh = {};
            orchestrator->RequestShutdown();
            orchestrator->Join();
            orchestrator.reset();
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyFrameOrchestratorBlindTest, PrepareEncodeOverlapBackpressurePreservesPacketAndZeroIdleWakeups)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteOnSubmit = true;
            cfg.autoCompleteUploads  = true;
            MockRenderBackend backend(cfg);

            FrameOrchestratorInit init;
            init.inflightFrames    = 2u;
            init.maxPendingPackets = 8u;
            init.frameWorkers      = 2u;
            init.prepareWorkers    = 2u;
            init.encodeWorkers     = 2u;

            auto created = FrameOrchestrator::Create(backend, init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
            auto orchestrator = std::get<std::unique_ptr<FrameOrchestrator>>(std::move(created));

            const auto host    = orchestrator->GetResourceHost();
            const auto matData = MakeTestMaterialData();
            auto       mesh    = host->CreateMesh(MakeTriangleMesh(0.2f, 0.5f), MakeTestUuid(2101u), 1u);
            auto       mat     = host->CreateMaterialWithData(matData, MakeTestUuid(2102u), 1u, 1u);
            auto       inst    = host->CreateMaterialInstanceWithData(mat, matData, MakeTestUuid(2103u), 1u, 1u);

            const SceneId         sceneId{1u, 1u};
            const ViewId          viewId{1u, 1u};
            const ViewportId      vpId{1u, 1u};
            const RenderFeatureId featId{1u, 1u};
            auto                  feat = std::make_shared<ContractClearFeature>(Name("OverlapFeature"));
            feat->targetViewport       = vpId;

            constexpr uint32_t kEntityCount = 64u;
            {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = 1u;
                pkt->featureCommands.push_back(RegisterRenderFeature{featId, feat->GetName(), feat});
                pkt->commands.push_back(CreateScene{sceneId, SceneDesc{Name("BurstScene")}});
                pkt->commands.push_back(CreateViewport{vpId, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM, 0u}});

                RenderMeshDesc meshDesc;
                meshDesc.meshHandle     = mesh.GetHandle();
                meshDesc.materialHandle = inst.GetHandle();
                for (uint32_t e = 1u; e <= kEntityCount; ++e) {
                    CreateRenderEntity cmd;
                    cmd.id   = RenderEntityRef{sceneId, RenderEntityId{e, 1u}};
                    cmd.mesh = meshDesc;
                    pkt->commands.push_back(std::move(cmd));
                }
                ViewDesc vd;
                vd.scene          = sceneId;
                vd.output         = vpId;
                vd.cameraPosition = Vector3{0.f, 0.f, -2.f};
                pkt->commands.push_back(CreateView{viewId, vd});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
                ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            }

            std::vector<RendererEvent> events;
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasFrameCompleted(ev, 1u); }));

            // Burst 16 frames rapidly and verify strict ascending completion order.
            constexpr uint64_t kBurstEnd = 17u;
            for (uint64_t seq = 2u; seq <= kBurstEnd; ++seq) {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = seq;
                pkt->commands.push_back(SetRenderTransform{
                    RenderEntityRef{sceneId, RenderEntityId{1u, 1u}},
                    RenderIdentityMatrix(),
                    seq,
                });
                pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
                while (true) {
                    const auto res = orchestrator->TrySubmit(pkt);
                    if (res.status == PacketSubmitStatus::ACCEPTED) {
                        EXPECT_EQ(pkt, nullptr);
                        break;
                    }
                    ASSERT_EQ(res.status, PacketSubmitStatus::BUSY);
                    ASSERT_NE(pkt, nullptr);
                    EXPECT_EQ(pkt->sequence, seq);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }

            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasFrameCompleted(ev, kBurstEnd); }));

            uint64_t prevSeq    = 0u;
            uint64_t prevSerial = 0u;
            uint32_t completed  = 0u;
            for (const auto &ev : events) {
                if (const auto *done = std::get_if<FrameCompleted>(&ev)) {
                    EXPECT_GT(done->sequence, prevSeq);
                    EXPECT_GT(done->submissionSerial, prevSerial);
                    prevSeq    = done->sequence;
                    prevSerial = done->submissionSerial;
                    ++completed;
                }
            }
            EXPECT_EQ(completed, kBurstEnd);
            const auto burstTelemetry = orchestrator->GetTelemetry();
            EXPECT_EQ(burstTelemetry.submittedFrames, kBurstEnd);
            EXPECT_EQ(burstTelemetry.completedFrames, kBurstEnd);

            // Idle wakeup test: zero wakeups across an idle window after all work completes.
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            const uint64_t wakesBefore = orchestrator->GetThreadSystem()->Wakeup().WakeCount();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const uint64_t wakesAfter = orchestrator->GetThreadSystem()->Wakeup().WakeCount();
            EXPECT_EQ(wakesAfter, wakesBefore);

            // Backpressure BUSY preserves caller packet unmutated; retry after completion succeeds.
            backend.SetDeferCompletion(true);
            uint64_t                     nextSeq = kBurstEnd + 1u;
            std::unique_ptr<FramePacket> busyPacket;
            for (int attempt = 0; attempt < 64; ++attempt) {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = nextSeq;
                pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
                const auto res = orchestrator->TrySubmit(pkt);
                if (res.status == PacketSubmitStatus::BUSY) {
                    ASSERT_NE(pkt, nullptr);
                    EXPECT_EQ(pkt->sequence, nextSeq);
                    busyPacket = std::move(pkt);
                    break;
                }
                ASSERT_EQ(res.status, PacketSubmitStatus::ACCEPTED);
                ++nextSeq;
            }
            ASSERT_NE(busyPacket, nullptr);

            backend.SetDeferCompletion(false);
            backend.CompleteAll();
            const uint64_t retriedSeq = busyPacket->sequence;
            const auto     retryDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            while (std::chrono::steady_clock::now() < retryDeadline && busyPacket != nullptr) {
                const auto res = orchestrator->TrySubmit(busyPacket);
                if (res.status == PacketSubmitStatus::ACCEPTED) {
                    break;
                }
                ASSERT_EQ(res.status, PacketSubmitStatus::BUSY);
                backend.CompleteAll();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            EXPECT_EQ(busyPacket, nullptr);
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [retriedSeq](const auto &ev) { return HasFrameCompleted(ev, retriedSeq); }));

            inst = {};
            mat  = {};
            mesh = {};
            orchestrator->RequestShutdown();
            orchestrator->Join();
            orchestrator.reset();
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyFrameOrchestratorBlindTest, FeatureRetirementAndPersistentHandlesOutlivingBackendStayLeakFree)
        {
            FramePersistentImage  escapedImage;
            FramePersistentBuffer escapedBuffer;

            {
                MockRenderBackendConfig cfg;
                cfg.autoCompleteOnSubmit = true;
                cfg.autoCompleteUploads  = true;
                MockRenderBackend backend(cfg);

                FrameOrchestratorInit init;
                init.inflightFrames = 2u;
                init.frameWorkers   = 2u;

                auto created = FrameOrchestrator::Create(backend, init);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
                auto orchestrator = std::get<std::unique_ptr<FrameOrchestrator>>(std::move(created));

                const ViewportId      vpId{1u, 1u};
                const RenderFeatureId featRetireId{1u, 1u};
                const RenderFeatureId featEscapeId{2u, 1u};

                auto retireFeat                          = std::make_shared<ContractClearFeature>(Name("RetireFeat"));
                retireFeat->targetViewport               = vpId;
                retireFeat->createPersistentOnFirstFrame = true;
                retireFeat->createShaderOnFirstFrame     = true;

                auto escapeFeat                          = std::make_shared<ContractClearFeature>(Name("EscapeFeat"));
                escapeFeat->createPersistentOnFirstFrame = true;
                escapeFeat->leakPersistentPastRetire     = true;

                // Frame 1: create persistent image, persistent buffer, and feature shader.
                {
                    auto pkt      = std::make_unique<FramePacket>();
                    pkt->sequence = 1u;
                    pkt->featureCommands.push_back(RegisterRenderFeature{featRetireId, retireFeat->GetName(), retireFeat});
                    pkt->featureCommands.push_back(RegisterRenderFeature{featEscapeId, escapeFeat->GetName(), escapeFeat});
                    pkt->commands.push_back(
                        CreateViewport{vpId, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM, 0u}});
                    pkt->extensions.push_back(FrameExtensionPayload{.feature = retireFeat->GetName()});
                    pkt->extensions.push_back(FrameExtensionPayload{.feature = escapeFeat->GetName()});
                    ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
                }

                std::vector<RendererEvent> events;
                ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasFrameCompleted(ev, 1u); }));
                EXPECT_TRUE(retireFeat->persistentImage.IsValid());
                EXPECT_TRUE(retireFeat->persistentBuffer.IsValid());
                EXPECT_TRUE(retireFeat->ownedShader.IsValid());
                const uint32_t buffersBeforeRetire = backend.GetLiveResourceCounts().buffers;
                EXPECT_GT(backend.GetLiveResourceCounts().shaders, 0u);
                EXPECT_GE(buffersBeforeRetire, 2u);

                escapedImage  = escapeFeat->persistentImage;
                escapedBuffer = escapeFeat->persistentBuffer;
                EXPECT_TRUE(escapedImage.IsValid());
                EXPECT_TRUE(escapedBuffer.IsValid());

                // Frame 2: retire retireFeat explicitly and verify RenderFeatureRetired + OnRetired + shader release.
                {
                    auto pkt      = std::make_unique<FramePacket>();
                    pkt->sequence = 2u;
                    pkt->featureCommands.push_back(RetireRenderFeature{featRetireId});
                    pkt->extensions.push_back(FrameExtensionPayload{.feature = escapeFeat->GetName()});
                    ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
                }

                ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [featRetireId](const auto &ev) {
                    for (const auto &item : ev) {
                        if (const auto *retired = std::get_if<RenderFeatureRetired>(&item)) {
                            if (retired->feature == featRetireId) {
                                return true;
                            }
                        }
                    }
                    return false;
                }));
                EXPECT_EQ(retireFeat->retiredCount.load(), 1u);
                backend.ReclaimRetired();
                EXPECT_EQ(backend.GetLiveResourceCounts().shaders, 0u);
                EXPECT_LT(backend.GetLiveResourceCounts().buffers, buffersBeforeRetire);

                orchestrator->RequestShutdown();
                orchestrator->Join();
                orchestrator.reset();
                backend.WaitIdle();
                backend.ReclaimRetired();
                EXPECT_EQ(backend.GetActiveFrameContextCount(), 0u);
            }

            // Destroying persistent handles AFTER orchestrator AND backend destruction must not UAF.
            escapedImage  = {};
            escapedBuffer = {};
            EXPECT_FALSE(escapedImage.IsValid());
            EXPECT_FALSE(escapedBuffer.IsValid());
        }

        TEST(SimplifyFrameOrchestratorBlindTest, ExternalAlreadyActiveFrameContextWorksWithoutAttachDetach)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteOnSubmit = true;
            cfg.autoCompleteUploads  = true;
            MockRenderBackend backend(cfg);

            auto ctxRes = backend.CreateFrameContext();
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
            auto externalCtx = std::get<std::unique_ptr<IFrameContext>>(std::move(ctxRes));

            FrameOrchestratorInit init;
            init.inflightFrames       = 2u;
            init.frameWorkers         = 2u;
            init.externalFrameContext = externalCtx.get();

            auto created = FrameOrchestrator::Create(backend, init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
            auto orchestrator = std::get<std::unique_ptr<FrameOrchestrator>>(std::move(created));

            const ViewportId      vpId{1u, 1u};
            const RenderFeatureId featId{1u, 1u};
            auto                  feat = std::make_shared<ContractClearFeature>(Name("ExternalCtxFeat"));
            feat->targetViewport       = vpId;

            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, feat->GetName(), feat});
            pkt->commands.push_back(CreateViewport{vpId, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{8u, 8u}, PixelFormat::RGBA8_UNORM, 0u}});
            pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

            std::vector<RendererEvent> events;
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasFrameCompleted(ev, 1u); }));

            orchestrator->RequestShutdown();
            orchestrator->Join();
            orchestrator.reset();

            // External context remains valid for caller without any Detach/Attach ceremony.
            auto slotRes = externalCtx->BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(externalCtx->Discard(std::get<BackendFrameSlot>(slotRes))));

            externalCtx.reset();
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyFrameOrchestratorBlindTest, FatalDeviceLostTransitionsFailFastToFailedDrainsAllQueuedPacketsAndLeaksZeroHandles)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteOnSubmit = false;
            cfg.autoCompleteUploads  = true;
            cfg.inflightFrames       = 1u;
            MockRenderBackend backend(cfg);

            FrameOrchestratorInit init;
            init.inflightFrames    = 1u;
            init.maxPendingPackets = 6u;
            init.frameWorkers      = 2u;

            auto created = FrameOrchestrator::Create(backend, init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
            auto orchestrator = std::get<std::unique_ptr<FrameOrchestrator>>(std::move(created));

            const ViewportId      vpId{1u, 1u};
            const RenderFeatureId featId{1u, 1u};
            auto                  feat        = std::make_shared<ContractClearFeature>(Name("FatalLossFeat"));
            feat->targetViewport              = vpId;
            feat->createPersistentOnFirstFrame = true;
            feat->createShaderOnFirstFrame    = true;

            // Submit frame 1 so it occupies the sole GPU slot while autoCompleteOnSubmit=false.
            {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = 1u;
                pkt->featureCommands.push_back(RegisterRenderFeature{featId, feat->GetName(), feat});
                pkt->commands.push_back(CreateViewport{vpId, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM, 0u}});
                pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
                ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            }

            std::vector<RendererEvent> events;
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [&backend](const auto &ev) {
                return HasPacketApplied(ev, 1u) && !backend.GetSubmittedFrames().empty();
            }));

            // Queue frames 2, 3, 4 behind in-flight frame 1.
            for (uint64_t seq = 2u; seq <= 4u; ++seq) {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = seq;
                pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
                ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);
            }

            // Inject fatal DEVICE_LOST and release frame 1; orchestrator must fail-fast to FAILED.
            backend.InjectNextFrameSubmitRejected(FrameError{FrameErrorCode::DEVICE_LOST, "Mock fatal submit device lost"});
            backend.InjectDeviceLost("Mock fatal device lost");
            backend.CompleteAll();

            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [&](const auto &ev) {
                if (orchestrator->GetState() != OrchestratorState::FAILED) {
                    return false;
                }
                for (uint64_t seq = 1u; seq <= 4u; ++seq) {
                    if (!HasFrameCompleted(ev, seq) && !HasRendererFailure(ev, seq)) {
                        return false;
                    }
                }
                return true;
            }));

            EXPECT_EQ(orchestrator->GetState(), OrchestratorState::FAILED);
            for (uint64_t seq = 2u; seq <= 4u; ++seq) {
                EXPECT_TRUE(HasRendererFailure(events, seq)) << "Missing RendererFailure for queued packet " << seq;
            }

            // New submits after FAILED must be rejected without consuming caller packet.
            {
                auto pkt      = std::make_unique<FramePacket>();
                pkt->sequence = 5u;
                pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
                const auto rejected = orchestrator->TrySubmit(pkt);
                EXPECT_EQ(rejected.status, PacketSubmitStatus::REJECTED);
                EXPECT_NE(pkt, nullptr);
            }

            orchestrator->RequestShutdown();
            orchestrator->Join();
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasRendererStopped(ev); }));
            EXPECT_EQ(feat->retiredCount.load(), 1u);

            orchestrator.reset();
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

        TEST(SimplifyFrameOrchestratorBlindTest, FatalCompileErrorTransitionsFailFastToFailedAndLeaksZeroHandles)
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteOnSubmit = true;
            cfg.autoCompleteUploads  = true;
            MockRenderBackend backend(cfg);

            FrameOrchestratorInit init;
            init.inflightFrames = 2u;
            init.frameWorkers   = 2u;

            auto created = FrameOrchestrator::Create(backend, init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
            auto orchestrator = std::get<std::unique_ptr<FrameOrchestrator>>(std::move(created));

            const ViewportId      vpId{1u, 1u};
            const RenderFeatureId featId{1u, 1u};
            auto                  feat        = std::make_shared<ContractClearFeature>(Name("FatalCompileFeat"));
            feat->targetViewport              = vpId;
            feat->createPersistentOnFirstFrame = true;

            backend.InjectNextCompileFailure(FrameError{FrameErrorCode::DEVICE_LOST, "Mock fatal compile failure"});

            auto pkt      = std::make_unique<FramePacket>();
            pkt->sequence = 1u;
            pkt->featureCommands.push_back(RegisterRenderFeature{featId, feat->GetName(), feat});
            pkt->commands.push_back(CreateViewport{vpId, ViewportDesc{ViewportKind::OFFSCREEN, Extent2D{16u, 16u}, PixelFormat::RGBA8_UNORM, 0u}});
            pkt->extensions.push_back(FrameExtensionPayload{.feature = feat->GetName()});
            ASSERT_EQ(orchestrator->TrySubmit(pkt).status, PacketSubmitStatus::ACCEPTED);

            std::vector<RendererEvent> events;
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [&](const auto &ev) {
                return orchestrator->GetState() == OrchestratorState::FAILED && HasRendererFailure(ev, 1u);
            }));

            auto latePkt      = std::make_unique<FramePacket>();
            latePkt->sequence = 2u;
            EXPECT_EQ(orchestrator->TrySubmit(latePkt).status, PacketSubmitStatus::REJECTED);
            EXPECT_NE(latePkt, nullptr);

            orchestrator->RequestShutdown();
            orchestrator->Join();
            ASSERT_TRUE(DrainEventsUntil(*orchestrator, events, [](const auto &ev) { return HasRendererStopped(ev); }));
            EXPECT_EQ(feat->retiredCount.load(), 1u);

            orchestrator.reset();
            backend.WaitIdle();
            backend.ReclaimRetired();
            ExpectZeroLiveBackendResources(backend);
        }

    } // namespace
} // namespace sky::aurora
