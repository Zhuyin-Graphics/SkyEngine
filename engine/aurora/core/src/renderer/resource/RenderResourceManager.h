#pragma once

#include "RenderThreadSystem.h"
#include "resource/PagedSlotMap.h"
#include "resource/UnifiedGeometryPool.h"
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <common/SerialRetirementQueue.h>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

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

    using TextureDecodeFn     = std::function<std::variant<FrameError, DecodedTextureData>(BackgroundWorkerContext &)>;
    using MeshDecodeFn        = std::function<std::variant<FrameError, DecodedMeshData>(BackgroundWorkerContext &)>;
    using MaterialParamPackFn = std::function<std::variant<FrameError, MaterialParamBlob>(BackgroundWorkerContext &)>;

    // Movable atomic monotonic pin serial; Prepare workers never access it, allowing Coordinator pins during overlapped Prepare.
    struct PinSerial {
        std::atomic<uint64_t> value{0};

        PinSerial() = default;
        PinSerial(uint64_t v) noexcept : value(v) {}
        PinSerial(const PinSerial &other) noexcept : value(other.Load()) {}
        PinSerial &operator=(const PinSerial &other) noexcept
        {
            value.store(other.Load(), std::memory_order_relaxed);
            return *this;
        }
        PinSerial(PinSerial &&other) noexcept : value(other.Load()) {}
        PinSerial &operator=(PinSerial &&other) noexcept
        {
            value.store(other.Load(), std::memory_order_relaxed);
            return *this;
        }
        uint64_t Load() const noexcept
        {
            return value.load(std::memory_order_acquire);
        }
        void RaiseTo(uint64_t serial) noexcept
        {
            uint64_t cur = value.load(std::memory_order_relaxed);
            while (cur < serial && !value.compare_exchange_weak(cur, serial, std::memory_order_release, std::memory_order_relaxed)) {
            }
        }
    };

    struct TextureResourceSlot {
        Uuid             assetKey;
        uint64_t         revision            = 0;
        uint64_t         usageVariant        = 0;
        uint64_t         deviceEpoch         = 0;
        uint64_t         bindingVersion      = 1;
        BackendImageDesc desc;
        ResidencyState   state               = ResidencyState::UNLOADED;
        uint32_t         residentTopMip      = UINT32_MAX;
        uint32_t         requestedTopMip     = 0;
        ImageHandle      gpuImage;
        BindlessHandle   bindless;
        uint64_t         gpuBytes            = 0;
        uint32_t         refCount            = 0;
        PinSerial        pinnedUntilSerial;
        uint64_t         pendingUploadSerial = 0;
        uint32_t         pendingUploadCount  = 0;
        bool             registerBindless    = false;
        std::string      lastError;
        uint32_t         lruPrev = UINT32_MAX;
        uint32_t         lruNext = UINT32_MAX;
        bool             inLru   = false;
    };

    struct MeshResourceSlot {
        Uuid                                                        assetKey;
        uint64_t                                                    revision           = 0;
        uint64_t                                                    usageVariant       = 0;
        uint64_t                                                    deviceEpoch        = 0;
        uint64_t                                                    bindingVersion     = 1;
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
        uint32_t                                                    refCount            = 0;
        PinSerial                                                   pinnedUntilSerial;
        uint64_t                                                    pendingUploadSerial = 0;
        bool                                                        retainCpuGeometry   = false;
        uint32_t                                                    cpuGeometryRefCount = 0;
        std::shared_ptr<const CpuPickableGeometry>                  cpuGeometry;
        std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuGeometryLoader;
        std::shared_ptr<const std::vector<uint8_t>>                 cpuVertices;
        std::shared_ptr<const std::vector<uint8_t>>                 cpuIndices;
        std::string                                                 lastError;
        uint32_t                                                    lruPrev = UINT32_MAX;
        uint32_t                                                    lruNext = UINT32_MAX;
        bool                                                        inLru   = false;
    };

    struct MaterialTemplateSlot {
        Uuid                                      assetKey;
        uint64_t                                  revision          = 0;
        uint64_t                                  usageVariant      = 0;
        uint64_t                                  deviceEpoch       = 0;
        uint64_t                                  bindingVersion    = 1;
        ResidencyState                            state             = ResidencyState::UNLOADED;
        MaterialSchema                            schema;
        bool                                      hasSchemaLayout   = false;
        MaterialParamBlob                         defaultBlob;
        MaterialRenderState                       opaqueRenderState;
        bool                                      usesBindless      = false;
        MaterialInstanceResHandle                 defaultInstanceHandle;
        ShaderHandle                              placeholderShader;
        std::vector<MaterialVariantShaderEntry>   variants;
        bool                                      ownsShaders       = true;
        std::shared_ptr<const RenderMaterialData> materialData;
        uint32_t                                  refCount          = 0;
        PinSerial                                 pinnedUntilSerial;
        std::string                               lastError;
    };

    struct MaterialInstanceSlot {
        Uuid                                      assetKey;
        uint64_t                                  revision       = 0;
        uint64_t                                  usageVariant   = 0;
        uint64_t                                  deviceEpoch    = 0;
        uint64_t                                  bindingVersion = 1;
        MaterialTemplateResHandle                 templateHandle;
        ResidencyState                            state          = ResidencyState::UNLOADED;
        MaterialParamBlob                         params;
        SceneSurfaceFacts                         surfaceFacts;
        MaterialParamSlice                        paramSlice;
        std::shared_ptr<const RenderMaterialData> materialData;
        std::map<Name, ShaderDataValue>           scalarOverrides;
        std::map<Name, TextureResHandle>          textureOverrides;
        std::map<uint32_t, RenderResourceKey>     textureKeyBindings;
        uint32_t                                  refCount          = 0;
        PinSerial                                 pinnedUntilSerial;
        std::string                               lastError;
    };

    struct PersistentBufferSlot {
        BackendBufferDesc desc;
        BufferHandle      gpuBuffer;
        BindlessHandle    bindless;
        PinSerial         pinnedUntilSerial;
        uint64_t          version           = 1;
    };

    struct PersistentImageSlot {
        BackendImageDesc desc;
        ImageHandle      gpuImage;
        BindlessHandle   bindless;
        PinSerial        pinnedUntilSerial;
        uint64_t         version           = 1;
    };

    // Single-writer Coordinator resource store with 6 fixed-page SlotMaps, background decode/pack,
    // 3-tier budgets, O(1) LRU eviction, persistent 256B MaterialParamBuffer pool, and lock-free Prepare reads.
    class RenderResourceManager final {
    public:
        static std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
        Create(IRenderBackend &backend, RenderThreadSystem &threads, SerialRetirementQueue &retirementQueue,
               const RenderResourceBudgetConfig &budget = {});

        ~RenderResourceManager();

        RenderResourceManager(const RenderResourceManager &)            = delete;
        RenderResourceManager &operator=(const RenderResourceManager &) = delete;

        // Coordinator frame-boundary mutation APIs (must not be called while Prepare read scope is active).
        void                                       SetResourceHost(std::weak_ptr<RenderResourceHost> host) noexcept;
        FrameOperationResult                       UpdateTextureSubRegion(TextureResHandle handle, const TextureSubRegionUpdate &update, uint64_t currentSubmitSerial);
        FrameOperationResult                       SubscribeCpuGeometry(MeshResHandle handle);
        FrameOperationResult                       UnsubscribeCpuGeometry(MeshResHandle handle);
        std::shared_ptr<const CpuPickableGeometry> GetCpuGeometry(MeshResHandle handle) const;
        FrameOperationResult                       ApplyResourceOps(std::span<const ResourceOp> ops, uint64_t currentSubmitSerial);

        // Stage-2/3 Coordinator query helpers.
        std::optional<RenderResourceMetadata>                               FindMeshMetadata(const RenderResourceKey &key) const;
        std::optional<std::pair<RenderResourceKey, RenderResourceMetadata>> FindResidentMesh(const RenderResourceKey &desired) const;
        std::optional<RenderResourceKey>                                    FindResidentMaterialKey(const RenderResourceKey &desired) const;
        MeshResHandle                                                       FindMeshHandleByKey(const RenderResourceKey &desired) const noexcept;
        MaterialInstanceResHandle                                           FindMaterialInstanceHandleByKey(const RenderResourceKey &desired) const noexcept;
        TextureResHandle                                                    FindTextureHandleByKey(const RenderResourceKey &desired) const noexcept;
        void                                                                PinActiveFrameResources(uint64_t submitSerial);
        std::shared_ptr<const ISceneGeometryResolver>                       CreateSceneGeometryResolverSnapshot() const;
        std::vector<ResourceStateChanged>                                   DrainStateEvents();

        FrameOperationResult RequestTextureLoad(TextureResHandle handle, Uuid assetKey, uint64_t revision, TextureDecodeFn decodeFn);
        FrameOperationResult RequestTextureHotReload(TextureResHandle handle, uint64_t newRevision, TextureDecodeFn decodeFn);
        FrameOperationResult RequestMeshLoad(MeshResHandle handle, Uuid assetKey, uint64_t revision, MeshDecodeFn decodeFn);
        FrameOperationResult RequestMeshHotReload(MeshResHandle handle, uint64_t newRevision, MeshDecodeFn decodeFn);

        FrameOperationResult RegisterMaterialTemplate(MaterialTemplateResHandle               handle,
                                                      Uuid                                    assetKey,
                                                      uint64_t                                revision,
                                                      ShaderHandle                            placeholderShader,
                                                      std::vector<MaterialVariantShaderEntry> variants,
                                                      bool                                    ownsShaders = true);

        FrameOperationResult RegisterMaterialTemplateLayout(MaterialTemplateResHandle               handle,
                                                            Uuid                                    assetKey,
                                                            uint64_t                                revision,
                                                            MaterialSchema                          schema,
                                                            MaterialParamBlob                       defaultBlob,
                                                            MaterialRenderState                     opaqueRenderState,
                                                            ShaderHandle                            placeholderShader,
                                                            std::vector<MaterialVariantShaderEntry> variants,
                                                            bool                                    usesBindless = false,
                                                            bool                                    ownsShaders  = true);

        FrameOperationResult HotReloadMaterialTemplate(MaterialTemplateResHandle               handle,
                                                       uint64_t                                newRevision,
                                                       std::vector<MaterialVariantShaderEntry> variants,
                                                       uint64_t                                retireAfterSerial);

        FrameOperationResult RequestMaterialInstancePack(MaterialInstanceResHandle handle,
                                                         Uuid                      assetKey,
                                                         uint64_t                  revision,
                                                         MaterialTemplateResHandle templateHandle,
                                                         MaterialParamPackFn       packFn);

        FrameOperationResult ApplyMaterialInstanceBlob(MaterialInstanceResHandle handle,
                                                       Uuid                      assetKey,
                                                       uint64_t                  revision,
                                                       MaterialTemplateResHandle templateHandle,
                                                       MaterialParamBlob         blob,
                                                       SceneSurfaceFacts         surfaceFacts,
                                                       uint64_t                  currentSubmitSerial);

        FrameOperationResult UpdateMaterialInstanceOverride(MaterialInstanceResHandle      handle,
                                                            Name                           paramName,
                                                            std::optional<ShaderDataValue> scalarValue,
                                                            TextureResHandle               textureHandle,
                                                            uint64_t                       currentSubmitSerial);

        FrameOperationResult ResetMaterialInstanceOverride(MaterialInstanceResHandle handle,
                                                           Name                      paramName,
                                                           uint64_t                  currentSubmitSerial);

        std::variant<FrameError, std::span<const RasterVertexAttribute>> ResolveCachedVertexInputs(MeshResHandle meshHandle, ShaderHandle shader);

        std::variant<FrameError, BufferResHandle> CreatePersistentBuffer(const BackendBufferDesc &desc, bool registerBindless = false);
        FrameOperationResult                      DestroyPersistentBuffer(BufferResHandle handle, uint64_t retireAfterSerial);

        std::variant<FrameError, ImageResHandle> CreatePersistentImage(const BackendImageDesc &desc, bool registerBindless = false);
        FrameOperationResult                     DestroyPersistentImage(ImageResHandle handle, uint64_t retireAfterSerial);

        void AddTextureRef(TextureResHandle handle);
        void ReleaseTextureRef(TextureResHandle handle);
        void AddMeshRef(MeshResHandle handle);
        void ReleaseMeshRef(MeshResHandle handle);

        void PinTexture(TextureResHandle handle, uint64_t serial);
        void PinMesh(MeshResHandle handle, uint64_t serial);
        void PinMaterialTemplate(MaterialTemplateResHandle handle, uint64_t serial);
        void PinMaterialInstance(MaterialInstanceResHandle handle, uint64_t serial);
        void PinPersistentBuffer(BufferResHandle handle, uint64_t serial);
        void PinPersistentImage(ImageResHandle handle, uint64_t serial);

        FrameOperationResult DestroyTexture(TextureResHandle handle, uint64_t retireAfterSerial);
        FrameOperationResult DestroyMesh(MeshResHandle handle, uint64_t retireAfterSerial);
        FrameOperationResult DestroyMaterialTemplate(MaterialTemplateResHandle handle, uint64_t retireAfterSerial);
        FrameOperationResult DestroyMaterialInstance(MaterialInstanceResHandle handle, uint64_t retireAfterSerial = 0);

        // Execute strictly on Coordinator when !IsPrepareReadActive(): merges async jobs,
        // completes/throttles streaming uploads, reclaims retired handles, and runs O(1) LRU eviction.
        FrameOperationResult BeginFrameBoundary(uint64_t currentSubmitSerial, uint64_t completedSerial);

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
        const PersistentBufferSlot *FindPersistentBufferReadOnly(BufferResHandle handle) const noexcept;
        const PersistentImageSlot  *FindPersistentImageReadOnly(ImageResHandle handle) const noexcept;

        RenderResourceTelemetry GetTelemetry() const noexcept;
        bool                    IsDeviceLost() const noexcept;
        uint32_t                PendingUploadCount() const noexcept;

        void OnDeviceLost() noexcept;
        void Shutdown() noexcept;

    private:
        struct IntrusiveLru {
            uint32_t head  = UINT32_MAX; // Oldest candidate (evicted first)
            uint32_t tail  = UINT32_MAX; // Most recently unreferenced
            uint32_t count = 0;
        };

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
            uint32_t shaderEpoch    = 0;

            bool operator<(const VertexInputCacheKey &rhs) const noexcept
            {
                return std::tie(meshIndex, meshGeneration, shaderIndex, shaderGen, shaderEpoch) <
                       std::tie(rhs.meshIndex, rhs.meshGeneration, rhs.shaderIndex, rhs.shaderGen, rhs.shaderEpoch);
            }
        };

        struct VertexInputCacheEntry {
            uint64_t                           meshBindingVersion = 0;
            std::vector<RasterVertexAttribute> attributes;
        };

        struct PendingTextureUpload {
            TextureResHandle   handle;
            uint64_t           revision          = 0;
            bool               isHotReload       = false;
            DecodedTextureData decoded;
            uint64_t           cpuBytes          = 0;
            uint64_t           stagedGpuBytes    = 0;
            ImageHandle        stagedImage;
            bool               stagedOwnedBySlot = false;
            uint64_t           lastUploadSerial  = 0;
            uint32_t           minUploadedMip    = UINT32_MAX;
            uint32_t           nextMipCursor     = 0;
        };

        struct PendingMeshUpload {
            MeshResHandle                              handle;
            uint64_t                                   revision    = 0;
            bool                                       isHotReload = false;
            DecodedMeshData                            decoded;
            std::optional<RenderMeshData>              renderMeshData;
            std::vector<float>                         lodDistances;
            std::shared_ptr<const CpuPickableGeometry> stagedCpuGeometry;
            uint64_t                                   cpuBytes    = 0;
        };

        struct StagedMeshSwapData {
            uint32_t                                    vertexSemanticMask = 0;
            AABB                                        bounds;
            std::vector<MeshLodRange>                   lods;
            std::optional<RenderMeshData>               renderMeshData;
            std::vector<float>                          lodDistances;
            GeometryPoolAllocation                      vertexAlloc{};
            GeometryPoolAllocation                      indexAlloc{};
            uint64_t                                    gpuBytes          = 0;
            bool                                        retainCpuGeometry = false;
            std::shared_ptr<const CpuPickableGeometry>  cpuGeometry;
            std::shared_ptr<const std::vector<uint8_t>> cpuVertices;
            std::shared_ptr<const std::vector<uint8_t>> cpuIndices;
        };

        struct InflightUploadTicket {
            uint64_t                            serial               = 0;
            uint64_t                            submitSerial         = 0;
            uint64_t                            bytes                = 0;
            uint64_t                            revision             = 0;
            bool                                isTexture            = false;
            bool                                isFullCompletion     = true;
            bool                                isHotReloadSwap      = false;
            bool                                isStagedIntermediate = false;
            bool                                isSubRegionUpdate    = false;
            bool                                requireNewerRevision = false;
            uint32_t                            topMip               = 0;
            TextureResHandle                    textureHandle;
            MeshResHandle                       meshHandle;
            ImageHandle                         stagedImage;
            BackendImageDesc                    stagedImageDesc;
            uint64_t                            stagedImageBytes       = 0;
            bool                                stagedRegisterBindless = false;
            std::shared_ptr<StagedMeshSwapData> stagedMesh;
        };

        RenderResourceManager(IRenderBackend &backend, RenderThreadSystem &threads, SerialRetirementQueue &retirementQueue,
                              const RenderResourceBudgetConfig &budget);

        FrameOperationResult                     InitFallbacks();
        std::variant<FrameError, SamplerHandle>  GetOrCreateCachedSampler(const Sampler::Descriptor &desc);
        std::variant<FrameError, MaterialParamSlice> AllocateMaterialParamSlice(uint32_t byteSize);
        FrameOperationResult                     UploadMaterialParamSlice(const MaterialParamSlice &slice, std::span<const uint8_t> bytes);
        void                                     ReturnMaterialParamSliceNow(const MaterialParamSlice &slice) noexcept;
        void                                     ScheduleFreeMaterialParamSlice(MaterialParamSlice slice, uint64_t retireAfterSerial);
        FrameOperationResult                     SyncInstanceParamSlice(MaterialInstanceSlot &slot, uint64_t retireSerial);
        void                                     PatchSubscribedMaterialsForTexture(TextureResHandle texHandle, bool residentNow);
        void                                     InvalidateVertexInputCacheForMesh(MeshResHandle handle) noexcept;

        void ScheduleDestroyImage(ImageHandle img, BindlessHandle bindless, uint64_t retireAfterSerial);
        void ScheduleDestroyBuffer(BufferHandle buf, BindlessHandle bindless, uint64_t retireAfterSerial);
        void ScheduleDestroyShader(ShaderHandle shader, uint64_t retireAfterSerial);

        void OnTextureDecoded(TextureResHandle handle, uint64_t revision, bool isHotReload, std::variant<FrameError, DecodedTextureData> result);
        void OnMeshDecoded(MeshResHandle handle, uint64_t revision, bool isHotReload, std::variant<FrameError, DecodedMeshData> result);
        void OnMaterialInstancePacked(MaterialInstanceResHandle handle, uint64_t revision, std::variant<FrameError, MaterialParamBlob> result);

        void                 AdvanceCompletedUploads(uint64_t currentSubmitSerial, uint64_t completedSerial);
        FrameOperationResult ProcessPendingUploads(uint64_t currentSubmitSerial);
        void                 EvictOverBudget(uint64_t completedSerial);

        void LruPushTexture(uint32_t index, TextureResourceSlot &slot) noexcept;
        void LruRemoveTexture(uint32_t index, TextureResourceSlot &slot) noexcept;
        void LruPushMesh(uint32_t index, MeshResourceSlot &slot) noexcept;
        void LruRemoveMesh(uint32_t index, MeshResourceSlot &slot) noexcept;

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

        IRenderBackend                   &backend;
        RenderThreadSystem               &threads;
        SerialRetirementQueue            &retirementQueue;
        RenderResourceBudgetConfig        budget;
        UnifiedGeometryPool               geometryPool;
        std::weak_ptr<RenderResourceHost> resourceHost;
        std::vector<ResourceStateChanged> stateEvents;

        std::array<ImageHandle, static_cast<size_t>(FallbackTextureKind::END)>    fallbacks{};
        std::array<BindlessHandle, static_cast<size_t>(FallbackTextureKind::END)> fallbackBindless{};

        std::vector<MaterialParamPage>                      materialParamPages;
        std::vector<std::pair<Sampler::Descriptor, SamplerHandle>> cachedSamplers;
        std::map<VertexInputCacheKey, VertexInputCacheEntry> vertexInputCache;

        PagedSlotMap<TextureResTag, TextureResourceSlot>           textures;
        PagedSlotMap<MeshResTag, MeshResourceSlot>                 meshes;
        PagedSlotMap<MaterialTemplateResTag, MaterialTemplateSlot> materialTemplates;
        PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> materialInstances;
        PagedSlotMap<BufferResTag, PersistentBufferSlot>           buffers;
        PagedSlotMap<ImageResTag, PersistentImageSlot>             images;

        IntrusiveLru textureLru;
        IntrusiveLru meshLru;

        std::deque<PendingTextureUpload> pendingTextureUploads;
        std::deque<PendingMeshUpload>    pendingMeshUploads;
        std::deque<InflightUploadTicket> inflightUploads;

        RenderResourceTelemetry            telemetry;
        uint64_t                           lastCompletedSerial = 0;
        uint64_t                           lastSubmitSerial    = 0;
        std::atomic<uint32_t>              prepareReadDepth{0};
        std::atomic<bool>                  deviceLost{false};
        bool                               shutdownDone = false;
        std::shared_ptr<std::atomic<bool>> aliveToken   = std::make_shared<std::atomic<bool>>(true);
    };

} // namespace sky::aurora
