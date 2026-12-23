#pragma once

#include "RenderThreadSystem.h"
#include "resource/PagedSlotMap.h"
#include "resource/UnifiedGeometryPool.h"
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <common/SerialRetirementQueue.h>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct DecodedImageMip {
        uint32_t             mipLevel    = 0;
        uint32_t             arrayLayer  = 0;
        Extent3D             extent{1, 1, 1};
        uint32_t             rowPitch    = 0;
        std::vector<uint8_t> bytes;
    };

    struct DecodedTextureData {
        BackendImageDesc             desc;
        std::vector<DecodedImageMip> mips;
        bool                         registerBindless = false;
    };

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
        Name         tag;
        uint16_t     vertexMask = 0;
        bool         skinned    = false;
        ShaderHandle shader;
    };

    using TextureDecodeFn      = std::function<std::variant<FrameError, DecodedTextureData>(BackgroundWorkerContext &)>;
    using MeshDecodeFn         = std::function<std::variant<FrameError, DecodedMeshData>(BackgroundWorkerContext &)>;
    using MaterialParamPackFn  = std::function<std::variant<FrameError, MaterialParamBlob>(BackgroundWorkerContext &)>;

    struct TextureResourceSlot {
        Uuid             assetKey;
        uint64_t         revision        = 0;
        uint64_t         bindingVersion  = 1;
        BackendImageDesc desc;
        ResidencyState   state           = ResidencyState::UNLOADED;
        uint32_t         residentTopMip  = UINT32_MAX;
        uint32_t         requestedTopMip = 0;
        ImageHandle      gpuImage;
        BindlessHandle   bindless;
        uint64_t         gpuBytes          = 0;
        uint32_t         refCount          = 0;
        uint64_t         pinnedUntilSerial   = 0;
        uint64_t         pendingUploadSerial = 0;
        uint32_t         pendingUploadCount  = 0;
        bool             registerBindless    = false;
        std::string      lastError;
        uint32_t         lruPrev = UINT32_MAX;
        uint32_t         lruNext = UINT32_MAX;
        bool             inLru   = false;
    };

    struct MeshResourceSlot {
        Uuid                                      assetKey;
        uint64_t                                  revision           = 0;
        uint64_t                                  bindingVersion     = 1;
        uint32_t                                  vertexSemanticMask = 0;
        AABB                                      bounds;
        std::vector<MeshLodRange>                 lods;
        ResidencyState                            state = ResidencyState::UNLOADED;
        BufferHandle                              vertexBuffer;
        uint64_t                                  vertexBufferOffset  = 0;
        uint64_t                                  vertexBufferSize    = 0;
        uint32_t                                  vertexPoolPage      = UINT32_MAX;
        BufferHandle                              indexBuffer;
        uint64_t                                  indexBufferOffset   = 0;
        uint64_t                                  indexBufferSize     = 0;
        uint32_t                                  indexPoolPage       = UINT32_MAX;
        GeometryPoolAllocation                    vertexAlloc{};
        GeometryPoolAllocation                    indexAlloc{};
        uint64_t                                  gpuBytes            = 0;
        uint32_t                                  refCount            = 0;
        uint64_t                                  pinnedUntilSerial   = 0;
        uint64_t                                  pendingUploadSerial = 0;
        bool                                      retainCpuGeometry   = false;
        std::shared_ptr<const std::vector<uint8_t>> cpuVertices;
        std::shared_ptr<const std::vector<uint8_t>> cpuIndices;
        std::string                               lastError;
        uint32_t                                  lruPrev = UINT32_MAX;
        uint32_t                                  lruNext = UINT32_MAX;
        bool                                      inLru   = false;
    };

    struct MaterialTemplateSlot {
        Uuid                                    assetKey;
        uint64_t                                revision          = 0;
        uint64_t                                bindingVersion    = 1;
        ResidencyState                          state             = ResidencyState::UNLOADED;
        ShaderHandle                            placeholderShader;
        std::vector<MaterialVariantShaderEntry> variants;
        bool                                    ownsShaders       = true;
        uint32_t                                refCount          = 0;
        uint64_t                                pinnedUntilSerial = 0;
        std::string                             lastError;
    };

    struct MaterialInstanceSlot {
        Uuid                      assetKey;
        uint64_t                  revision       = 0;
        uint64_t                  bindingVersion = 1;
        MaterialTemplateResHandle templateHandle;
        ResidencyState            state          = ResidencyState::UNLOADED;
        MaterialParamBlob         params;
        uint32_t                  refCount          = 0;
        uint64_t                  pinnedUntilSerial = 0;
        std::string               lastError;
    };

    struct PersistentBufferSlot {
        BackendBufferDesc desc;
        BufferHandle      gpuBuffer;
        BindlessHandle    bindless;
        uint64_t          pinnedUntilSerial = 0;
        uint64_t          version           = 1;
    };

    struct PersistentImageSlot {
        BackendImageDesc desc;
        ImageHandle      gpuImage;
        BindlessHandle   bindless;
        uint64_t         pinnedUntilSerial = 0;
        uint64_t         version           = 1;
    };

    // Single-writer Coordinator resource store with 6 fixed-page SlotMaps, background decode/pack,
    // 3-tier budgets, O(1) LRU eviction, atomic hot-reload, and lock-free Prepare read snapshots.
    class RenderResourceManager final {
    public:
        static std::variant<FrameError, std::unique_ptr<RenderResourceManager>>
        Create(IRenderBackend &backend, RenderThreadSystem &threads, SerialRetirementQueue &retirementQueue,
               const RenderResourceBudgetConfig &budget = {});

        ~RenderResourceManager();

        RenderResourceManager(const RenderResourceManager &)            = delete;
        RenderResourceManager &operator=(const RenderResourceManager &) = delete;

        // Coordinator frame-boundary mutation APIs (must not be called while Prepare read scope is active).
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
        FrameOperationResult HotReloadMaterialTemplate(MaterialTemplateResHandle               handle,
                                                       uint64_t                                newRevision,
                                                       std::vector<MaterialVariantShaderEntry> variants,
                                                       uint64_t                                retireAfterSerial);

        FrameOperationResult RequestMaterialInstancePack(MaterialInstanceResHandle handle,
                                                         Uuid                      assetKey,
                                                         uint64_t                  revision,
                                                         MaterialTemplateResHandle templateHandle,
                                                         MaterialParamPackFn       packFn);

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
        FrameOperationResult DestroyMaterialInstance(MaterialInstanceResHandle handle);

        // Execute strictly on Coordinator when !IsPrepareReadActive(): merges async jobs,
        // completes/throttles streaming uploads, reclaims retired handles, and runs O(1) LRU eviction.
        FrameOperationResult BeginFrameBoundary(uint64_t currentSubmitSerial, uint64_t completedSerial);

        // Marks parallel Prepare read window so accidental Coordinator mutations fail explicitly.
        void BeginPrepareReadScope() noexcept;
        void EndPrepareReadScope() noexcept;
        bool IsPrepareReadActive() const noexcept;

        // Lock-free read-only queries safe for concurrent RenderFramePool workers during Prepare.
        ImageHandle GetFallbackTexture(FallbackTextureKind kind) const noexcept;
        ImageHandle ResolveTextureImage(TextureResHandle handle, FallbackTextureKind fallback = FallbackTextureKind::WHITE) const noexcept;
        ShaderHandle ResolveMaterialShader(MaterialInstanceResHandle handle, Name tag, uint16_t vertexMask = 0, bool skinned = false) const noexcept;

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
            MeshResHandle   handle;
            uint64_t        revision    = 0;
            bool            isHotReload = false;
            DecodedMeshData decoded;
            uint64_t        cpuBytes    = 0;
        };

        struct StagedMeshSwapData {
            uint32_t                                    vertexSemanticMask = 0;
            AABB                                        bounds;
            std::vector<MeshLodRange>                   lods;
            GeometryPoolAllocation                      vertexAlloc{};
            GeometryPoolAllocation                      indexAlloc{};
            uint64_t                                    gpuBytes          = 0;
            bool                                        retainCpuGeometry = false;
            std::shared_ptr<const std::vector<uint8_t>> cpuVertices;
            std::shared_ptr<const std::vector<uint8_t>> cpuIndices;
        };

        struct InflightUploadTicket {
            uint64_t                            serial           = 0;
            uint64_t                            submitSerial     = 0;
            uint64_t                            bytes            = 0;
            uint64_t                            revision         = 0;
            bool                                isTexture              = false;
            bool                                isFullCompletion       = true;
            bool                                isHotReloadSwap        = false;
            bool                                isStagedIntermediate   = false;
            bool                                requireNewerRevision   = false;
            uint32_t                            topMip           = 0;
            TextureResHandle                    textureHandle;
            MeshResHandle                       meshHandle;
            ImageHandle                         stagedImage;
            BackendImageDesc                    stagedImageDesc;
            uint64_t                            stagedImageBytes = 0;
            bool                                stagedRegisterBindless = false;
            std::shared_ptr<StagedMeshSwapData> stagedMesh;
        };

        RenderResourceManager(IRenderBackend &backend, RenderThreadSystem &threads, SerialRetirementQueue &retirementQueue,
                              const RenderResourceBudgetConfig &budget);

        FrameOperationResult InitFallbacks();
        void                 ScheduleDestroyImage(ImageHandle img, BindlessHandle bindless, uint64_t retireAfterSerial);
        void                 ScheduleDestroyBuffer(BufferHandle buf, BindlessHandle bindless, uint64_t retireAfterSerial);
        void                 ScheduleDestroyShader(ShaderHandle shader, uint64_t retireAfterSerial);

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

        IRenderBackend            &backend;
        RenderThreadSystem        &threads;
        SerialRetirementQueue     &retirementQueue;
        RenderResourceBudgetConfig budget;
        UnifiedGeometryPool        geometryPool;

        std::array<ImageHandle, static_cast<size_t>(FallbackTextureKind::END)> fallbacks{};

        PagedSlotMap<TextureResTag, TextureResourceSlot>          textures;
        PagedSlotMap<MeshResTag, MeshResourceSlot>                meshes;
        PagedSlotMap<MaterialTemplateResTag, MaterialTemplateSlot> materialTemplates;
        PagedSlotMap<MaterialInstanceResTag, MaterialInstanceSlot> materialInstances;
        PagedSlotMap<BufferResTag, PersistentBufferSlot>          buffers;
        PagedSlotMap<ImageResTag, PersistentImageSlot>            images;

        IntrusiveLru textureLru;
        IntrusiveLru meshLru;

        std::deque<PendingTextureUpload> pendingTextureUploads;
        std::deque<PendingMeshUpload>    pendingMeshUploads;
        std::deque<InflightUploadTicket> inflightUploads;

        RenderResourceTelemetry         telemetry;
        std::atomic<uint32_t>           prepareReadDepth{0};
        std::atomic<bool>               deviceLost{false};
        bool                            shutdownDone = false;
        std::shared_ptr<std::atomic<bool>> aliveToken = std::make_shared<std::atomic<bool>>(true);
    };

} // namespace sky::aurora
