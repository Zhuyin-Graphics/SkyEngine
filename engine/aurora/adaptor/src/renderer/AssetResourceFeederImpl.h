#pragma once

#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/assets/SkinResource.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/renderer/ISkeletalRigSource.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/async/ThreadPool.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/BulkIoService.h>
#include <framework/interface/Interface.h>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace sky::aurora {

    namespace detail {

        inline RendererError InvalidSceneAsset(std::string message)
        {
            return {.code = RendererErrorCode::INVALID_ARGUMENT, .message = std::move(message)};
        }

        inline constexpr size_t   MAX_SCENE_PROGRAM_ENTRIES = 4096;
        inline constexpr uint64_t MAX_SCENE_MESH_BYTES      = 64ull * 1024 * 1024;

        bool ComputeSceneImageBulkSpan(const Asset<Texture> &asset,
                                       RendererInfo          info,
                                       SceneImageUsage       usage,
                                       bool                 &outNeedsBulk,
                                       uint64_t             &outOffset,
                                       uint64_t             &outSize,
                                       RendererError        &outError);

        std::variant<RendererError, DecodedTextureData> ConvertSceneTextureDataWithBulk(const Asset<Texture>    &asset,
                                                                                        RendererInfo             info,
                                                                                        SceneImageUsage          usage,
                                                                                        std::span<const uint8_t> bulkBytes,
                                                                                        uint64_t                 bulkBaseOffset,
                                                                                        RenderImageLayout       *outLayout = nullptr);

        bool ComputeSceneMeshBulkSpan(const Asset<Mesh> &asset,
                                      RendererInfo       info,
                                      bool              &outNeedsBulk,
                                      uint64_t          &outOffset,
                                      uint64_t          &outSize,
                                      RendererError     &outError);

        std::variant<RendererError, MeshGeometryData> ConvertSceneMeshGeometryWithBulk(const Asset<Mesh>       &asset,
                                                                                       RendererInfo             info,
                                                                                       std::span<const uint8_t> bulkBytes,
                                                                                       uint64_t                 bulkBaseOffset,
                                                                                       std::vector<float>      *outLodDistances = nullptr);

    } // namespace detail

    struct AssetResourceFeeder::Impl final {
        struct AssetWatch final : IAssetEvent {
            AssetWatch(Uuid idIn, Impl &ownerIn) : id(idIn), owner(ownerIn)
            {
                AssetEvent::Connect(id, this);
            }
            ~AssetWatch() override
            {
                AssetEvent::DisConnect(id, this);
            }
            void OnAssetReload() override
            {
                owner.MarkWatchedDirty(id);
            }

            Uuid  id;
            Impl &owner;
        };

        using MeshCacheKey        = std::tuple<Uuid, API>;
        using TextureCacheKey     = std::tuple<Uuid, API, SceneImageUsage>;
        using CompiledMaterialKey = std::tuple<Uuid, API, uint16_t, bool>;
        using SceneMeshKey        = std::tuple<Uuid, Uuid, API, bool, bool>;
        using SkeletalKey         = std::tuple<Uuid, Uuid, Uuid, Uuid, API>;

        struct CachedMeshEntry {
            RenderMesh                    proxy;
            uint64_t                      revision      = 0;
            uint64_t                      assetRevision = 0;
            RendererInfo                  info{};
            VertexSemanticMask            semanticMask;
            uint32_t                      subMeshCount  = 1;
            bool                          hasSkinInputs = false;
            std::vector<uint32_t>         subMeshMaterialSlots;
            std::vector<Uuid>             materials;
            AABB                          bounds;
            bool                          dirty = false;
            std::optional<RendererError>  reloadError;
        };

        struct CachedTextureEntry {
            RenderTexture                proxy;
            uint64_t                     revision      = 0;
            uint64_t                     assetRevision = 0;
            RendererInfo                 info{};
            SceneImageUsage              usage = SceneImageUsage::MATERIAL;
            RenderImageLayout            layout;
            bool                         dirty = false;
            std::optional<RendererError> reloadError;
        };

        struct CompiledMaterialEntry {
            std::shared_ptr<const SceneMaterialResources> value;
            bool                                          isInstance    = false;
            Uuid                                          parentId;
            uint64_t                                      revision      = 0;
            uint64_t                                      assetRevision = 0;
            uint64_t                                      usageVariant  = 1;
            RendererInfo                                  info{};
            VertexSemanticMask                            vertexMask;
            bool                                          skeletal = false;
            bool                                          dirty    = false;
            std::optional<RendererError>                  reloadError;
        };

        struct CachedSceneMeshEntry {
            std::shared_ptr<const SceneMeshResources> value;
            bool                                      dirty = false;
        };

        struct CachedSkeletalEntry {
            std::shared_ptr<const SceneSkeletalResources> value;
            bool                                          dirty = false;
        };

        using CompiledProgram = std::variant<RendererError, RenderTechniqueData>;
        using ProgramKey      = std::tuple<API, std::string, std::string, std::string, std::string, uint64_t, std::string>;
        struct ProgramJob {
            CompiledProgram  result;
            std::atomic_bool ready{false};
        };
        struct ProgramInput {
            ShaderResources                            shaders;
            std::shared_ptr<const ShaderCompilerLease> compiler;
            API                                        backend;
            ShaderTechnique                            technique;
            ShaderTechniqueVariant                     variant;
            std::weak_ptr<ProgramJob>                  destination;
        };

        Impl(std::shared_ptr<RenderResourceHost>                  hostIn,
             ShaderResources                                      shadersIn,
             std::function<AssetPtr(const Uuid &)>                loaderIn,
             std::shared_ptr<const SceneMaterialCapabilitySource> capabilitiesIn,
             SceneMaterialCompilation                             compilation);
        ~Impl();

        template <typename ConvertedT, typename MetaT>
        struct PendingBulkJob {
            Uuid                                    assetInstance;
            BulkReadTokenPtr                        cancelToken;
            std::atomic<bool>                       ready{false};
            std::variant<RendererError, ConvertedT> result;
            MetaT                                   meta{};
        };
        using PendingMeshBulkJob    = PendingBulkJob<MeshGeometryData, std::vector<float>>;
        using PendingTextureBulkJob = PendingBulkJob<DecodedTextureData, RenderImageLayout>;

        void            CancelAllPendingBulkLocked();
        static uint64_t CurrentRigSerial();
        bool            HasShaderInputs() const;
        uint64_t        Revision() const;
        void            MarkWatchedDirty(const Uuid &id);
        void            Invalidate(const Uuid &assetId);
        void            Refresh();
        void            RefreshLocked();
        void            ApplyTargetedInvalidationsLocked(const std::unordered_set<Uuid> &roots);
        void            ReloadDirtyCachesLocked();

        AssetPtr LoadAssetLocked(const Uuid &id);

        std::variant<std::monostate, RendererError, CachedMeshEntry *>
        AcquireMeshLocked(const Uuid &id, const RendererInfo &info, bool checkSkinMode, bool expectedSkeletal);
        std::variant<std::monostate, RendererError, CachedTextureEntry *>
        AcquireTextureLocked(const Uuid &id, const RendererInfo &info, SceneImageUsage usage);

        SceneResourceResult ResolveGeometryLocked(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info, bool skeletal, bool instanced);
        SceneMaterialResult ResolveMaterialLocked(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal);
        SceneSkeletalResult ResolveSkeletalLocked(const Uuid &id, const Uuid &material, const Uuid &skinId, const Uuid &rigId, RendererInfo info);

        // Material compilation helpers (defined in SceneMaterialResolver.cpp).
        static std::variant<RendererError, ShaderDataValue> TypedProperty(const MaterialPropertyData &property);
        static std::optional<ShaderTarget>                  Target(API backend);
        static uint64_t                                     LayoutFingerprint(const ShaderReflection &reflection, uint64_t seed);
        const GlobalVariantLayout                          &PipelineLayout();
        std::variant<RendererError, ShaderTechniqueVariant> ResolveTechniqueVariant(const ShaderTechnique                &technique,
                                                                                    API                                   backend,
                                                                                    VertexSemanticMask                    mask,
                                                                                    const ShaderVariant                  &pipelineValues,
                                                                                    std::span<const MaterialPropertyData> properties);
        std::optional<RendererError>                        BindMaterialParameters(std::span<const MaterialPropertyData> properties,
                                                                                   const ShaderParameterTable           &table,
                                                                                   RenderMaterialTechnique              &technique,
                                                                                   RendererInfo                          info,
                                                                                   std::vector<RenderTexture>           &texturesOut,
                                                                                   std::unordered_set<Uuid>             &textureUuidsOut,
                                                                                   bool                                 &pending);
        std::optional<CompiledProgram>                      PollProgram(API backend, const ShaderTechnique &technique, const ShaderTechniqueVariant &variant);
        std::variant<RendererError, std::pair<RenderMaterialData, uint64_t>> CompileMaterialData(const Uuid                 &id,
                                                                                                 const MaterialAssetData    *data,
                                                                                                 RendererInfo                info,
                                                                                                 bool                        skeletal,
                                                                                                 VertexSemanticMask          vertexMask,
                                                                                                 std::vector<RenderTexture> &texturesOut,
                                                                                                 std::unordered_set<Uuid>   &textureUuidsOut,
                                                                                                 bool                       &pending);
        SceneSurfaceFacts                                                    ResolveSurfaceFacts(const Uuid              &id,
                                                                                                 const MaterialAssetData &material,
                                                                                                 uint64_t                 revision) const;

        std::shared_ptr<RenderResourceHost>                  host;
        ShaderResources                                      shaders;
        bool                                                 hasShaderResources = false;
        std::function<AssetPtr(const Uuid &)>                loader;
        std::shared_ptr<const SceneMaterialCapabilitySource> capabilities;

        mutable std::mutex                             mutex;
        std::map<Uuid, AssetPtr>                       assets;
        std::map<Uuid, std::unique_ptr<AssetWatch>>    watches;
        std::map<Uuid, Uuid>                           materialParents;
        std::map<Uuid, std::unordered_set<Uuid>>       materialTextureDeps;
        std::map<Uuid, std::optional<AABB>>            bounds;
        std::unordered_map<Uuid, uint64_t>             trackedRevisions;

        std::map<MeshCacheKey, CachedMeshEntry>               meshProxies;
        std::map<TextureCacheKey, CachedTextureEntry>         textureProxies;
        std::map<CompiledMaterialKey, CompiledMaterialEntry>  compiledMaterials;
        std::map<SceneMeshKey, CachedSceneMeshEntry>          sceneMeshCache;
        std::map<SkeletalKey, CachedSkeletalEntry>            skeletalCache;
        SkinBindingCache                                      skinBindings;

        std::atomic<uint64_t>                  manualSerial{0};
        std::atomic<uint64_t>                  watchedSerial{0};
        std::shared_ptr<std::atomic<uint64_t>> asyncCompletionSerial = std::make_shared<std::atomic<uint64_t>>(0);
        std::mutex                             watchMutex;
        std::unordered_set<Uuid>               manualDirty;
        std::unordered_set<Uuid>               watchedDirty;
        uint64_t                               lastManualSerial          = 0;
        uint64_t                               lastWatchedSerial         = 0;
        uint64_t                               lastAsyncCompletionSerial = 0;
        uint64_t                               lastProductSerial         = AssetManager::Get()->GetProductChangeSerial();
        const ISkeletalRigSource              *lastRigSource             = Interface<ISkeletalRigSource>::Get()->GetApi();
        uint64_t                               lastRigSerial             = lastRigSource ? lastRigSource->GetChangeSerial() : 0u;
        uint64_t                               dirtyEpoch                = 0;
        uint64_t                               lastReloadedEpoch         = 0;
        std::atomic<uint64_t>                  sourceRevision{1};

        GlobalVariantLayout                               pipelineLayout;
        bool                                              pipelineLayoutReady = false;
        std::string                                       pipelineError;
        std::map<ProgramKey, std::shared_ptr<ProgramJob>> programs;
        std::map<MeshCacheKey, std::shared_ptr<PendingMeshBulkJob>>          pendingMeshJobs;
        std::map<TextureCacheKey, std::shared_ptr<PendingTextureBulkJob>>    pendingTextureJobs;
        bool                                                                 asyncMode = false;
        std::unique_ptr<ThreadPool>                                          compilerPool;
    };

} // namespace sky::aurora
