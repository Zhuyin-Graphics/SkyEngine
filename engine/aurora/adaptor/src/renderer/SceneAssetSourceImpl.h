#pragma once

#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/assets/SkinResource.h>
#include <aurora/adaptor/renderer/SceneAssetSource.h>
#include <aurora/renderer/ISkeletalRigSource.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/async/ThreadPool.h>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetManager.h>
#include <framework/interface/Interface.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_set>
#include <variant>
#include <vector>

namespace sky::aurora::detail {

    inline RendererError InvalidSceneAsset(std::string message)
    {
        return {.code = RendererErrorCode::INVALID_ARGUMENT, .message = std::move(message)};
    }

    inline constexpr size_t   MAX_SCENE_PROGRAM_ENTRIES = 4096;
    inline constexpr uint64_t MAX_SCENE_MESH_BYTES      = 64ull * 1024 * 1024;

    class SceneAssetSource final : public ISceneResourceSource {
    public:
        template <typename T>
        struct CacheEntry {
            std::shared_ptr<const T> value;
            uint64_t                 used = 0;
        };

        struct ResolveScope {
            explicit ResolveScope(SceneAssetSource &source, const Uuid &geometry = {}) : source(source), geometry(geometry)
            {
                ++source.resolveDepth;
                if (geometry)
                    source.resolvingGeometry.push_back(geometry);
            }
            ~ResolveScope()
            {
                if (geometry)
                    source.resolvingGeometry.pop_back();
                if (--source.resolveDepth == 0 && source.pruneAssets)
                    source.PruneAssets();
            }
            SceneAssetSource &source;
            Uuid              geometry;
        };

        struct AssetWatch final : IAssetEvent {
            AssetWatch(Uuid id, SceneAssetSource &source) : id(id), source(source)
            {
                AsseEvent::Connect(id, this);
            }
            ~AssetWatch() override
            {
                AsseEvent::DisConnect(id, this);
            }
            void OnAssetReload() override
            {
                source.MarkWatchedReload(id);
            }
            void OnAssetReset() override
            {
                ++source.revision;
            }
            Uuid              id;
            SceneAssetSource &source;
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

        SceneAssetSource(ShaderResources                                      inShaders,
                         std::function<AssetPtr(const Uuid &)>                load,
                         std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                         SceneMaterialCompilation                             compilation,
                         SceneAssetSourceLimits                               inLimits);
        ~SceneAssetSource() override;

        uint64_t            CachedCpuPayloadBytes() const override;
        static uint64_t     CurrentRigSerial();
        uint64_t            Revision() const override;
        void                MarkWatchedReload(const Uuid &id);
        bool                Invalidate(const Uuid &) override;
        std::optional<AABB> MeshBounds(const Uuid &id) const override;
        void                Refresh();

        SceneResourceResult ResolveMesh(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info) override;
        SceneResourceResult ResolveInstancedMesh(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info) override;
        SceneMaterialResult ResolveMaterial(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal) override;
        SceneSkeletalResult ResolveSkeletal(const Uuid &id, const Uuid &material, const Uuid &skinId, const Uuid &rigId, RendererInfo info) override;
        SceneImageResult    ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage usage) override;

        // Shared across SceneMeshConversion.cpp, SceneMaterialResolver.cpp, and SceneAssetSource.cpp.
        SceneResourceResult ResolveGeometry(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info, bool skeletal, bool instanced);
        SceneMaterialResult ResolveMaterialData(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal);

        uint64_t      Touch();
        bool          EvictOldest();
        void          PruneUnusedMeshPayloads();
        void          MeasurePayloads(const SceneMeshResources *candidate, uint64_t &bytes, std::unordered_set<const ShaderStageArtifact *> &artifacts) const;
        void          RecountPayloads();
        bool          ReserveMesh(const SceneMeshResources &candidate, uint64_t &bytes, std::unordered_set<const ShaderStageArtifact *> &artifacts);
        bool          ReservePayload(const RenderResourcePayload &payload, uint64_t &bytes, std::unordered_set<const ShaderStageArtifact *> &artifacts);
        void          PruneAssets();
        RendererError LoadFailure(const Uuid &id, const char *message) const;
        AssetPtr      Load(const Uuid &id);

        template <typename Map>
        void EvictLeastUsed(Map &entries)
        {
            const auto oldest =
                std::min_element(entries.begin(), entries.end(), [](const auto &a, const auto &b) { return a.second.used < b.second.used; });
            entries.erase(oldest);
            pruneAssets = true;
            PruneUnusedMeshPayloads();
            RecountPayloads();
        }

        template <typename F>
        void VisitPayloads(F &&visit) const
        {
            for (const auto &[key, payload] : meshPayloads)
                visit(*payload);
            for (const auto &[key, entry] : imageCache)
                visit(*entry.value);
            for (const auto &[key, entry] : materialCache) {
                visit(entry.value->material);
                for (const auto &payload : entry.value->dependencies)
                    visit(*payload);
            }
            for (const auto &[key, entry] : cache)
                for (const auto &payload : entry.value->payloads)
                    visit(*payload);
            for (const auto &[key, entry] : skeletalCache)
                for (const auto &payload : entry.value->geometry->payloads)
                    visit(*payload);
        }

        static std::variant<RendererError, ShaderDataValue> TypedProperty(const MaterialPropertyData &property);
        static std::optional<ShaderTarget>                  Target(API backend);
        static uint64_t                                     LayoutFingerprint(const ShaderReflection &reflection, uint64_t seed);
        const GlobalVariantLayout                          &PipelineLayout();
        std::variant<RendererError, ShaderTechniqueVariant> ResolveTechniqueVariant(const ShaderTechnique                &technique,
                                                                                    API                                   backend,
                                                                                    VertexSemanticMask                    mask,
                                                                                    const ShaderVariant                  &pipelineValues,
                                                                                    std::span<const MaterialPropertyData> properties);
        std::optional<RendererError>                        BindMaterialParameters(std::span<const MaterialPropertyData>                      properties,
                                                                                   const ShaderParameterTable                                &table,
                                                                                   RenderMaterialTechnique                                   &technique,
                                                                                   RendererInfo                                               info,
                                                                                   std::vector<std::shared_ptr<const RenderResourcePayload>> &images,
                                                                                   bool                                                      &pending);
        std::optional<CompiledProgram>                      PollProgram(API backend, const ShaderTechnique &technique, const ShaderTechniqueVariant &variant);
        std::variant<RendererError, RenderResourcePayload>  MaterialPayload(const Uuid                                                &id,
                                                                            const MaterialAssetData                                   *data,
                                                                            RendererInfo                                               info,
                                                                            bool                                                       skeletal,
                                                                            VertexSemanticMask                                         vertexMask,
                                                                            std::vector<std::shared_ptr<const RenderResourcePayload>> &images,
                                                                            bool                                                      &pending);

        ShaderResources                                                                                shaders;
        std::function<AssetPtr(const Uuid &)>                                                          loader;
        std::map<Uuid, AssetPtr>                                                                       assets;
        std::map<Uuid, Uuid>                                                                           materialParents;
        std::map<std::tuple<Uuid, Uuid, API, uint64_t, bool, bool>, CacheEntry<SceneMeshResources>>    cache;
        std::map<std::tuple<Uuid, Uuid, Uuid, Uuid, API, uint64_t>, CacheEntry<SceneSkeletalResources>> skeletalCache;
        std::map<std::tuple<Uuid, API, uint64_t, uint16_t, bool>, CacheEntry<SceneMaterialResources>>  materialCache;
        std::vector<Uuid>                                                                              resolvingGeometry;
        std::map<std::tuple<Uuid, API, uint64_t, bool>, std::shared_ptr<const RenderResourcePayload>>  meshPayloads;
        std::unordered_set<const ShaderStageArtifact *>                                                chargedArtifacts;
        SkinBindingCache                                                                               skinBindings;
        std::map<std::tuple<Uuid, API, uint64_t, SceneImageUsage>, CacheEntry<RenderResourcePayload>>  imageCache;
        std::atomic<uint64_t>                                                                          revision{1};
        std::atomic<uint64_t>                                                                          watchedSerial{0};
        std::mutex                                                                                     watchMutex;
        std::unordered_set<Uuid>                                                                       watchedDirty;
        uint64_t                                                                                       lastManualRevision = 1;
        uint64_t                                                                                       lastWatchedSerial  = 0;
        uint64_t                                                                                       lastProductSerial  = AssetManager::Get()->GetProductChangeSerial();
        const ISkeletalRigSource                                                                      *lastRigSource      = Interface<ISkeletalRigSource>::Get()->GetApi();
        uint64_t                                                                                       lastRigSerial      = lastRigSource ? lastRigSource->GetChangeSerial() : 0u;
        uint64_t                                                                                       loadedRevision     = 1 + lastProductSerial + lastRigSerial;
        std::map<Uuid, std::optional<AABB>>                                                            bounds;
        std::map<Uuid, std::unique_ptr<AssetWatch>>                                                    watches;
        uint64_t                                                                                       cachedBytes  = 0;
        uint64_t                                                                                       useClock     = 0;
        uint32_t                                                                                       resolveDepth = 0;
        bool                                                                                           pruneAssets  = false;
        std::shared_ptr<const SceneMaterialCapabilitySource>                                           capabilities;
        SceneAssetSourceLimits                                                                         limits;
        GlobalVariantLayout                                                                            pipelineLayout;
        bool                                                                                           pipelineLayoutReady = false;
        std::string                                                                                    pipelineError;
        std::map<ProgramKey, std::shared_ptr<ProgramJob>>                                              programs;
        std::unique_ptr<ThreadPool>                                                                    compilerPool;
    };

} // namespace sky::aurora::detail
