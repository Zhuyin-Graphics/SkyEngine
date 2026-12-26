#pragma once

#include "resource/PagedSlotMap.h"
#include "resource/UnifiedGeometryPool.h"
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

    class FrameSamplerCache;
    class RenderThreadSystem;

    struct MeshLodRange {
        uint32_t vertexOffset        = 0;
        uint32_t vertexCount         = 0;
        uint32_t indexOffset         = 0;
        uint32_t indexCount          = 0;
        float    screenSizeThreshold = 0.f;
    };

    struct DecodedMeshData {
        uint32_t                  vertexSemanticMask = 0;
        AABB                      bounds;
        std::vector<MeshLodRange> lods;
        std::vector<uint8_t>      vertexBytes;
        std::vector<uint8_t>      indexBytes;
        bool                      retainCpuGeometry = false;
    };

    struct MaterialVariantShaderEntry {
        Name                                    tag;
        uint16_t                                vertexMask       = 0;
        bool                                    skinned          = false;
        ShaderHandle                            shader;
        ShaderVariant                           pipeline;
        bool                                    pipelineAgnostic = false;
        MaterialRenderState                     renderState;
        std::shared_ptr<const ShaderReflection> reflection;
    };

    struct TextureResourceSlot {
        Uuid             assetKey;
        uint64_t         revision           = 0;
        uint64_t         nextQueuedRevision = 0;
        uint64_t         usageVariant       = 0;
        uint64_t         bindingVersion     = 1;
        BackendImageDesc desc;
        ResidencyState   state            = ResidencyState::UNLOADED;
        ImageHandle      gpuImage;
        BindlessHandle   bindless;
        uint64_t         gpuBytes         = 0;
        ResourceLastUse  lastUse;
        SyncPoint        pendingUploadSync;
        bool             registerBindless = false;
        std::string      lastError;
    };

    struct MeshResourceSlot {
        Uuid                                                        assetKey;
        uint64_t                                                    revision           = 0;
        uint64_t                                                    nextQueuedRevision = 0;
        uint64_t                                                    usageVariant       = 0;
        uint64_t                                                    bindingVersion     = 1;
        uint64_t                                                    boundsVersion      = 0;
        uint32_t                                                    vertexSemanticMask = 0;
        AABB                                                        bounds;
        std::vector<MeshLodRange>                                   lods;
        RenderMeshData                                              renderMeshData;
        std::vector<float>                                          lodDistances;
        ResidencyState                                              state = ResidencyState::UNLOADED;
        BufferHandle                                                vertexBuffer;
        uint64_t                                                    vertexBufferOffset  = 0;
        uint64_t                                                    vertexBufferSize    = 0;
        uint32_t                                                    vertexPoolPage      = UINT32_MAX;
        BufferHandle                                                indexBuffer;
        uint64_t                                                    indexBufferOffset   = 0;
        uint64_t                                                    indexBufferSize     = 0;
        uint32_t                                                    indexPoolPage       = UINT32_MAX;
        GeometryPoolAllocation                                      vertexAlloc{};
        GeometryPoolAllocation                                      indexAlloc{};
        uint64_t                                                    gpuBytes            = 0;
        ResourceLastUse                                             lastUse;
        SyncPoint                                                   pendingUploadSync;
        bool                                                        retainCpuGeometry   = false;
        uint32_t                                                    cpuGeometryRefCount = 0;
        std::shared_ptr<const CpuPickableGeometry>                  cpuGeometry;
        std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuGeometryLoader;
        std::shared_ptr<const std::vector<uint8_t>>                 cpuVertices;
        std::shared_ptr<const std::vector<uint8_t>>                 cpuIndices;
        std::string                                                 lastError;
    };

    struct MaterialTemplateSlot {
        Uuid                                      assetKey;
        uint64_t                                  revision           = 0;
        uint64_t                                  nextQueuedRevision = 0;
        uint64_t                                  usageVariant       = 0;
        uint64_t                                  bindingVersion     = 1;
        ResidencyState                            state              = ResidencyState::UNLOADED;
        MaterialSchema                            schema;
        bool                                      hasSchemaLayout    = false;
        MaterialParamBlob                         defaultBlob;
        std::map<uint32_t, RenderResourceKey>     defaultTextureKeyBindings;
        MaterialRenderState                       opaqueRenderState;
        bool                                      usesBindless       = false;
        MaterialInstanceResHandle                 defaultInstanceHandle;
        ShaderHandle                              placeholderShader;
        std::vector<MaterialVariantShaderEntry>   variants;
        bool                                      ownsShaders        = true;
        std::shared_ptr<const RenderMaterialData> materialData;
        ResourceLastUse                           lastUse;
        std::string                               lastError;
    };

    struct MaterialInstanceSlot {
        Uuid                                      assetKey;
        uint64_t                                  revision           = 0;
        uint64_t                                  nextQueuedRevision = 0;
        uint64_t                                  usageVariant       = 0;
        uint64_t                                  bindingVersion     = 1;
        MaterialTemplateResHandle                 templateHandle;
        ResidencyState                            state              = ResidencyState::UNLOADED;
        MaterialParamBlob                         params;
        SceneSurfaceFacts                         surfaceFacts;
        MaterialParamSlice                        paramSlice;
        ResourceLastUse                           paramSliceLastUse;
        std::shared_ptr<const RenderMaterialData> materialData;
        std::map<Name, ShaderDataValue>           scalarOverrides;
        std::map<Name, TextureResHandle>          textureOverrides;
        std::map<uint32_t, RenderResourceKey>     textureKeyBindings;
        ResourceLastUse                           lastUse;
        std::string                               lastError;
    };

    // Single-writer Coordinator resource store with 4 fixed-page SlotMaps, host ResourceOp pipeline,
    // whole-texture single-batch uploads, COW MaterialParamBuffer pool, and lock-free Prepare reads.
    class RenderResourceManager final {
    public:
        static std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
        Create(IRenderBackend &backend, const RenderResourceBudgetConfig &budget = {});
        static std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
        Create(IRenderBackend &backend, RenderThreadSystem &threads, const RenderResourceBudgetConfig &budget = {});

        ~RenderResourceManager();

        RenderResourceManager(const RenderResourceManager &)            = delete;
        RenderResourceManager &operator=(const RenderResourceManager &) = delete;

        // Coordinator frame-boundary mutation APIs (must not be called while Prepare read scope is active).
        void                                       SetResourceHost(std::weak_ptr<RenderResourceHost> host) noexcept;
        FrameOperationResult                       UpdateTextureSubRegion(TextureResHandle handle, const TextureSubRegionUpdate &update);
        FrameOperationResult                       SubscribeCpuGeometry(MeshResHandle handle);
        FrameOperationResult                       UnsubscribeCpuGeometry(MeshResHandle handle);
        std::shared_ptr<const CpuPickableGeometry> GetCpuGeometry(MeshResHandle handle) const;
        FrameOperationResult                       ApplyResourceOps(std::span<const ResourceOp> ops);

        TextureResHandle                              FindTextureHandleByKey(const RenderResourceKey &desired) const noexcept;
        std::shared_ptr<const ISceneGeometryResolver> CreateSceneGeometryResolverSnapshot() const;
        std::vector<ResourceStateChanged>             DrainStateEvents();

        FrameOperationResult UpdateMaterialInstanceOverride(MaterialInstanceResHandle      handle,
                                                            Name                           paramName,
                                                            std::optional<ShaderDataValue> scalarValue,
                                                            TextureResHandle               textureHandle);

        FrameOperationResult ResetMaterialInstanceOverride(MaterialInstanceResHandle handle, Name paramName);

        std::variant<FrameError, std::span<const RasterVertexAttribute>> ResolveCachedVertexInputs(MeshResHandle meshHandle, ShaderHandle shader);

        // Compose-time multi-timeline usage stamping (thread-safe across concurrent IFrameContexts).
        void RecordTextureUse(TextureResHandle handle, SyncPoint sync) noexcept;
        void RecordMeshUse(MeshResHandle handle, SyncPoint sync) noexcept;
        void RecordMaterialTemplateUse(MaterialTemplateResHandle handle, SyncPoint sync) noexcept;
        void RecordMaterialInstanceUse(MaterialInstanceResHandle handle, SyncPoint sync) noexcept;

        FrameOperationResult DestroyTexture(TextureResHandle handle);
        FrameOperationResult DestroyMesh(MeshResHandle handle);
        FrameOperationResult DestroyMaterialTemplate(MaterialTemplateResHandle handle);
        FrameOperationResult DestroyMaterialInstance(MaterialInstanceResHandle handle);

        // Execute strictly on Coordinator when !IsPrepareReadActive(): completes/submits uploads and reclaims retired handles.
        FrameOperationResult BeginFrameBoundary();

        // Marks parallel Prepare read window so accidental Coordinator mutations fail explicitly.
        void BeginPrepareReadScope() noexcept;
        void EndPrepareReadScope() noexcept;
        bool IsPrepareReadActive() const noexcept;

        // Lock-free read-only queries safe for concurrent RenderFramePool workers during Prepare.
        ImageHandle                       GetFallbackTexture(FallbackTextureKind kind) const noexcept;
        BindlessHandle                    GetFallbackTextureBindless(FallbackTextureKind kind) const noexcept;
        ImageHandle                       ResolveTextureImage(TextureResHandle handle, FallbackTextureKind fallback = FallbackTextureKind::WHITE) const noexcept;
        uint32_t                          ResolveTextureBindlessIndex(TextureResHandle handle, FallbackTextureKind fallback = FallbackTextureKind::WHITE) const noexcept;
        ShaderHandle                      ResolveMaterialShader(MaterialInstanceResHandle handle, Name tag, uint16_t vertexMask = 0, bool skinned = false) const noexcept;
        const MaterialVariantShaderEntry *ResolveMaterialVariant(MaterialInstanceResHandle handle,
                                                                 Name                      tag,
                                                                 uint16_t                  vertexMask,
                                                                 bool                      skinned,
                                                                 const ShaderVariant      &pipelineValues) const noexcept;

        const TextureResourceSlot  *FindTextureReadOnly(TextureResHandle handle) const noexcept;
        const MeshResourceSlot     *FindMeshReadOnly(MeshResHandle handle) const noexcept;
        const MaterialTemplateSlot *FindMaterialTemplateReadOnly(MaterialTemplateResHandle handle) const noexcept;
        const MaterialInstanceSlot *FindMaterialInstanceReadOnly(MaterialInstanceResHandle handle) const noexcept;

        RenderResourceTelemetry GetTelemetry() const noexcept;
        uint32_t                PendingUploadCount() const noexcept;
        bool                    HasInflightUploads() const noexcept;

        void Shutdown(bool backendIsIdle = true) noexcept;

    private:
        struct LazyTriangleMeshCache;

        struct MaterialParamPage {
            BufferHandle                               buffer;
            uint32_t                                   capacity = 0;
            uint32_t                                   cursor   = 0;
            std::vector<std::pair<uint32_t, uint32_t>> freeRanges;
        };

        struct VertexInputCacheKey {
            uint32_t meshIndex      = 0;
            uint32_t meshGeneration = 0;
            uint32_t shaderIndex    = 0;
            uint32_t shaderGen      = 0;

            bool operator<(const VertexInputCacheKey &rhs) const noexcept
            {
                return std::tie(meshIndex, meshGeneration, shaderIndex, shaderGen) <
                       std::tie(rhs.meshIndex, rhs.meshGeneration, rhs.shaderIndex, rhs.shaderGen);
            }
        };

        struct VertexInputCacheEntry {
            uint64_t                           meshBindingVersion = 0;
            std::vector<RasterVertexAttribute> attributes;
        };

        struct PendingTextureUpload {
            TextureResHandle   handle;
            uint64_t           revision    = 0;
            bool               isHotReload = false;
            DecodedTextureData decoded;
            uint64_t           cpuBytes    = 0;
        };

        struct PendingMeshUpload {
            MeshResHandle                                               handle;
            uint64_t                                                    revision           = 0;
            bool                                                        isHotReload        = false;
            DecodedMeshData                                             decoded;
            std::optional<RenderMeshData>                               renderMeshData;
            std::vector<float>                                          lodDistances;
            bool                                                        hasStagedCpuUpdate = false;
            std::function<std::shared_ptr<const CpuPickableGeometry>()> stagedCpuGeometryLoader;
            std::shared_ptr<const CpuPickableGeometry>                  stagedCpuGeometry;
            uint64_t                                                    cpuBytes           = 0;
        };

        struct StagedMeshSwapData {
            uint32_t                                                    vertexSemanticMask = 0;
            AABB                                                        bounds;
            std::vector<MeshLodRange>                                   lods;
            std::optional<RenderMeshData>                               renderMeshData;
            std::vector<float>                                          lodDistances;
            GeometryPoolAllocation                                      vertexAlloc{};
            GeometryPoolAllocation                                      indexAlloc{};
            uint64_t                                                    gpuBytes           = 0;
            bool                                                        retainCpuGeometry  = false;
            bool                                                        hasStagedCpuUpdate = false;
            std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuGeometryLoader;
            std::shared_ptr<const CpuPickableGeometry>                  cpuGeometry;
            std::shared_ptr<const std::vector<uint8_t>>                 cpuVertices;
            std::shared_ptr<const std::vector<uint8_t>>                 cpuIndices;
        };

        struct InflightUploadTicket {
            SyncPoint                           syncPoint;
            uint64_t                            bytes                  = 0;
            uint64_t                            revision               = 0;
            bool                                isTexture              = false;
            bool                                isHotReloadSwap        = false;
            bool                                isSubRegionUpdate      = false;
            bool                                requireNewerRevision   = false;
            TextureResHandle                    textureHandle;
            MeshResHandle                       meshHandle;
            ImageHandle                         stagedImage;
            BackendImageDesc                    stagedImageDesc;
            uint64_t                            stagedImageBytes       = 0;
            bool                                stagedRegisterBindless = false;
            std::shared_ptr<StagedMeshSwapData> stagedMesh;
        };

        RenderResourceManager(IRenderBackend &backend, const RenderResourceBudgetConfig &budget);

        static constexpr size_t kLastUseLockStripes = 64u;
        std::mutex             &LastUseMutex(uint32_t index) const noexcept
        {
            return lastUseLocks[index & (kLastUseLockStripes - 1u)];
        }
        RetireSet CaptureSlotRetireSet(uint32_t index, const ResourceLastUse &lastUse, SyncPoint extraSync = {}) const;
        void      RecordSlotUse(uint32_t index, ResourceLastUse &lastUse, SyncPoint sync) noexcept;
        void      DrainPendingInstanceErases() noexcept;

        FrameOperationResult                         InitFallbacks();
        FrameOperationResult                         CreateEmptyTextureImage(TextureResHandle          handle,
                                                                             TextureResourceSlot      &slot,
                                                                             const DecodedTextureData &decoded,
                                                                             uint64_t                  revision,
                                                                             bool                      isHotReload);
        std::variant<FrameError, MaterialParamSlice> AllocateMaterialParamSlice(uint32_t byteSize);
        FrameOperationResult                         UploadMaterialParamSlice(const MaterialParamSlice &slice, std::span<const uint8_t> bytes);
        void                                         ReturnMaterialParamSliceNow(const MaterialParamSlice &slice) noexcept;
        void                                         ScheduleFreeMaterialParamSlice(MaterialParamSlice slice, RetireSet retireSet);
        FrameOperationResult                         SyncCandidateParamSlice(MaterialInstanceResHandle handle,
                                                                             MaterialInstanceSlot     &slot,
                                                                             std::span<const uint8_t>  candidateUniformBytes);
        void                                         PatchSubscribedMaterialsForTexture(TextureResHandle texHandle, bool residentNow);
        void                                         InvalidateVertexInputCacheForMesh(MeshResHandle handle) noexcept;

        void ScheduleDestroyImage(ImageHandle img, BindlessHandle bindless, RetireSet retireSet);
        void ScheduleDestroyBuffer(BufferHandle buf, BindlessHandle bindless, RetireSet retireSet);
        void ScheduleDestroyShader(ShaderHandle shader, RetireSet retireSet);

        void                 HandleFailedUpload(const InflightUploadTicket &ticket);
        void                 AdvanceCompletedUploads();
        FrameOperationResult ProcessPendingUploads();

        void                 EmitStateEvent(const RenderResourceKey &key, ResidencyState state, uint64_t serial = 0, RendererError error = {});
        FrameOperationResult CompileTemplateVariants(const RenderMaterialData                &data,
                                                     std::vector<MaterialVariantShaderEntry> &outVariants,
                                                     MaterialSchema                          &outSchema,
                                                     MaterialRenderState                     &outOpaqueState,
                                                     MaterialParamBlob                       &outDefaultBlob,
                                                     std::map<uint32_t, RenderResourceKey>   &outTextureKeys);
        FrameOperationResult MergeMissingTemplateVariants(MaterialTemplateSlot &tpl, const RenderMaterialData &data);
        FrameOperationResult BuildInstanceBlobFromData(const MaterialTemplateSlot            &tpl,
                                                       const RenderMaterialData              &data,
                                                       MaterialParamBlob                     &outBlob,
                                                       SceneSurfaceFacts                     &outFacts,
                                                       std::map<uint32_t, RenderResourceKey> &outTextureKeys);

        struct RetireGate {
            std::mutex mutex;
            bool       alive = true;
        };

        IRenderBackend                        &backend;
        RenderResourceBudgetConfig             budget;
        UnifiedGeometryPool                    geometryPool;
        std::unique_ptr<FrameSamplerCache>     samplerCache;
        std::weak_ptr<RenderResourceHost>      resourceHost;
        std::vector<ResourceStateChanged>      stateEvents;
        std::shared_ptr<LazyTriangleMeshCache> triangleMeshCache;

        std::array<ImageHandle, static_cast<size_t>(FallbackTextureKind::END)>    fallbacks{};
        std::array<BindlessHandle, static_cast<size_t>(FallbackTextureKind::END)> fallbackBindless{};
        SyncPoint                                                                 fallbackUploadSync;

        mutable std::mutex                                   paramPoolMutex;
        std::vector<MaterialParamPage>                       materialParamPages;
        std::map<VertexInputCacheKey, VertexInputCacheEntry> vertexInputCache;

        mutable std::array<std::mutex, kLastUseLockStripes> lastUseLocks;
        mutable std::mutex                                  deferredEraseMutex;
        std::vector<MaterialInstanceResHandle>              pendingInstanceErases;

        PagedSlotMap<TextureResTag, TextureResourceSlot>           textures;
        PagedSlotMap<MeshResTag, MeshResourceSlot>                 meshes;
        PagedSlotMap<MaterialTemplateResTag, MaterialTemplateSlot> materialTemplates;
        PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> materialInstances;

        std::deque<PendingTextureUpload> pendingTextureUploads;
        std::deque<PendingMeshUpload>    pendingMeshUploads;
        std::deque<InflightUploadTicket> inflightUploads;

        RenderResourceTelemetry     telemetry;
        std::atomic<uint32_t>       prepareReadDepth{0};
        bool                        shutdownDone = false;
        std::shared_ptr<RetireGate> retireGate   = std::make_shared<RetireGate>();
    };

} // namespace sky::aurora
