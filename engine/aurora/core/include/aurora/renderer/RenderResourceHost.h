#pragma once

#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RenderResourceTypes.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace sky::aurora {

    enum class ResourceOpKind : uint8_t {
        CREATE_MESH,
        UPDATE_MESH,
        HOT_RELOAD_MESH,
        RELEASE_MESH,
        SUBSCRIBE_CPU_GEOMETRY,
        UNSUBSCRIBE_CPU_GEOMETRY,
        CREATE_TEXTURE,
        UPDATE_TEXTURE_SUBREGION,
        HOT_RELOAD_TEXTURE,
        RELEASE_TEXTURE,
        CREATE_MATERIAL_TEMPLATE,
        HOT_RELOAD_MATERIAL_TEMPLATE,
        RELEASE_MATERIAL_TEMPLATE,
        CREATE_MATERIAL_INSTANCE,
        UPDATE_MATERIAL_OVERRIDE,
        RESET_MATERIAL_OVERRIDE,
        HOT_RELOAD_MATERIAL_INSTANCE,
        RELEASE_MATERIAL_INSTANCE,
        END
    };

    struct ResourceOp {
        ResourceOpKind                                               kind = ResourceOpKind::END;
        MeshResHandle                                                mesh;
        TextureResHandle                                             texture;
        MaterialTemplateResHandle                                    materialTemplate;
        MaterialInstanceResHandle                                    materialInstance;
        Uuid                                                         assetKey;
        uint64_t                                                     revision     = 0;
        uint64_t                                                     usageVariant = 0;
        uint64_t                                                     deviceEpoch  = 0;
        std::shared_ptr<const MeshGeometryData>                      meshData;
        std::vector<float>                                           meshLodDistances;
        std::function<std::shared_ptr<const CpuPickableGeometry>()>  cpuGeometryLoader;
        std::shared_ptr<const DecodedTextureData>                    textureData;
        TextureSubRegionUpdate                                       subRegionUpdate;
        std::shared_ptr<const RenderMaterialData>                    materialData;
        std::optional<MaterialParamBlob>                             paramBlob;
        Name                                                         overrideName;
        std::optional<ShaderDataValue>                               overrideValue;
        TextureResHandle                                             overrideTexture;
    };

    // Thread-safe host-side proxy lifecycle registry and pending ResourceOp queue.
    class RenderResourceHost : public std::enable_shared_from_this<RenderResourceHost> {
        struct CreateTag {};

    public:
        static std::shared_ptr<RenderResourceHost> Create();

        explicit RenderResourceHost(CreateTag) {}
        RenderResourceHost(const RenderResourceHost &)            = delete;
        RenderResourceHost &operator=(const RenderResourceHost &) = delete;
        ~RenderResourceHost()                                     = default;

        RenderMesh     CreateMesh(MeshGeometryData data, Uuid assetKey = {}, uint64_t revision = 1);
        RenderTexture  CreateTexture(DecodedTextureData data, Uuid assetKey = {}, uint64_t revision = 1);
        RenderMaterial CreateMaterial(Uuid assetKey = {}, uint64_t revision = 1);

        // Metadata-bearing creation & in-place hot-reload helpers for L4 AssetResourceFeeder.
        RenderMesh     CreateMeshWithMetadata(MeshGeometryData                                            data,
                                              Uuid                                                        assetKey,
                                              uint64_t                                                    revision,
                                              uint64_t                                                    usageVariant,
                                              uint64_t                                                    deviceEpoch,
                                              std::vector<float>                                          lodDistances = {},
                                              std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuLoader    = {});
        RenderTexture  CreateTextureWithMetadata(DecodedTextureData data,
                                                 Uuid               assetKey,
                                                 uint64_t           revision,
                                                 uint64_t           usageVariant,
                                                 uint64_t           deviceEpoch);
        RenderMaterial CreateMaterialWithData(std::shared_ptr<const RenderMaterialData> materialData,
                                              Uuid                                      assetKey,
                                              uint64_t                                  revision,
                                              uint64_t                                  usageVariant,
                                              uint64_t                                  deviceEpoch);
        RenderMaterialInstance CreateMaterialInstanceWithData(const RenderMaterial                     &material,
                                                              std::shared_ptr<const RenderMaterialData> materialData,
                                                              Uuid                                      assetKey,
                                                              uint64_t                                  revision,
                                                              uint64_t                                  usageVariant,
                                                              uint64_t                                  deviceEpoch);

        FrameOperationResult HotReloadMesh(const RenderMesh                                           &mesh,
                                           MeshGeometryData                                            data,
                                           uint64_t                                                    newRevision,
                                           std::vector<float>                                          lodDistances = {},
                                           std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuLoader    = {});
        FrameOperationResult HotReloadTexture(const RenderTexture &texture, DecodedTextureData data, uint64_t newRevision);
        FrameOperationResult
        HotReloadMaterial(const RenderMaterial &material, std::shared_ptr<const RenderMaterialData> materialData, uint64_t newRevision);
        FrameOperationResult HotReloadMaterialInstance(const RenderMaterialInstance             &instance,
                                                       std::shared_ptr<const RenderMaterialData> materialData,
                                                       uint64_t                                  newRevision);

        std::vector<ResourceOp> DrainPendingOps();

        void Close() noexcept;
        bool IsClosed() const noexcept;

        uint32_t GetHostRefCount(MeshResHandle handle) const noexcept;
        uint32_t GetHostRefCount(TextureResHandle handle) const noexcept;
        uint32_t GetHostRefCount(MaterialTemplateResHandle handle) const noexcept;
        uint32_t GetHostRefCount(MaterialInstanceResHandle handle) const noexcept;

        uint32_t                                   GetCpuGeometrySubscriberCount(MeshResHandle handle) const noexcept;
        std::shared_ptr<const CpuPickableGeometry> GetCpuGeometry(MeshResHandle handle) const;
        void                                       PublishCpuGeometry(MeshResHandle handle, std::shared_ptr<const CpuPickableGeometry> geometry);

        // Invoked by RenderResourceManager after a handle's slot has been erased from PagedSlotMap.
        void NotifyMeshRetired(MeshResHandle handle) noexcept;
        void NotifyTextureRetired(TextureResHandle handle) noexcept;
        void NotifyMaterialTemplateRetired(MaterialTemplateResHandle handle) noexcept;
        void NotifyMaterialInstanceRetired(MaterialInstanceResHandle handle) noexcept;

    private:
        friend class RenderMesh;
        friend class RenderTexture;
        friend class RenderMaterial;
        friend class RenderMaterialInstance;

        static uint64_t PackHandle(uint32_t index, uint32_t generation) noexcept
        {
            return (static_cast<uint64_t>(generation) << 32u) | static_cast<uint64_t>(index);
        }

        bool RetainMesh(MeshResHandle handle) noexcept;
        void ReleaseMesh(MeshResHandle handle) noexcept;
        bool RetainTexture(TextureResHandle handle) noexcept;
        void ReleaseTexture(TextureResHandle handle) noexcept;
        bool RetainMaterial(MaterialTemplateResHandle handle) noexcept;
        void ReleaseMaterial(MaterialTemplateResHandle handle) noexcept;
        void ReleaseMaterialLocked(MaterialTemplateResHandle handle) noexcept;
        bool RetainMaterialInstance(MaterialInstanceResHandle handle) noexcept;
        void ReleaseMaterialInstance(MaterialInstanceResHandle handle) noexcept;

        FrameOperationResult      UpdateMesh(MeshResHandle handle, MeshGeometryData data);
        FrameOperationResult      SubscribeCpuGeometry(MeshResHandle handle);
        FrameOperationResult      UnsubscribeCpuGeometry(MeshResHandle handle);
        FrameOperationResult      UpdateTextureSubRegion(TextureResHandle handle, const TextureSubRegionUpdate &update);
        RenderMaterialInstance    CreateMaterialInstance(MaterialTemplateResHandle templateHandle, Uuid assetKey, uint64_t revision);
        RenderMaterialInstance    GetDefaultMaterialInstance(MaterialTemplateResHandle templateHandle);
        MaterialTemplateResHandle GetInstanceTemplateHandle(MaterialInstanceResHandle handle) const noexcept;
        FrameOperationResult      UpdateMaterialOverride(MaterialInstanceResHandle      handle,
                                                         Name                           name,
                                                         std::optional<ShaderDataValue> value,
                                                         TextureResHandle               texture);
        FrameOperationResult      ResetMaterialOverride(MaterialInstanceResHandle handle, Name name);

        struct MeshEntry {
            uint32_t                                                    refCount           = 0;
            uint32_t                                                    cpuSubscriberCount = 0;
            Uuid                                                        assetKey;
            std::shared_ptr<const CpuPickableGeometry>                  cpuGeometry;
            std::function<std::shared_ptr<const CpuPickableGeometry>()> cpuGeometryLoader;
        };

        struct TextureEntry {
            uint32_t         refCount = 0;
            Uuid             assetKey;
            BackendImageDesc desc;
        };

        struct MaterialEntry {
            uint32_t                  refCount = 0;
            Uuid                      assetKey;
            MaterialInstanceResHandle defaultInstance;
        };

        struct MaterialInstanceEntry {
            uint32_t                  refCount        = 0;
            Uuid                      assetKey;
            MaterialTemplateResHandle templateHandle;
            bool                      ownedByTemplate = false;
            bool                      retainsTemplate = false;
        };

        mutable std::mutex mutex;
        bool               closed = false;

        ResourceHandleAllocator<MeshResTag>             meshAllocator;
        ResourceHandleAllocator<TextureResTag>          textureAllocator;
        ResourceHandleAllocator<MaterialTemplateResTag> materialAllocator;
        ResourceHandleAllocator<MaterialInstanceResTag> instanceAllocator;

        std::unordered_map<uint64_t, MeshEntry>             meshes;
        std::unordered_map<uint64_t, TextureEntry>          textures;
        std::unordered_map<uint64_t, MaterialEntry>         materials;
        std::unordered_map<uint64_t, MaterialInstanceEntry> instances;

        std::vector<ResourceOp> pendingOps;
    };

} // namespace sky::aurora
