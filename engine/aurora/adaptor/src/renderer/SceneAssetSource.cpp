#include <aurora/adaptor/renderer/SceneAssetSource.h>

#include "SceneAssetSourceImpl.h"

#include <algorithm>
#include <limits>
#include <set>

namespace sky::aurora {
    namespace detail {

        SceneAssetSource::SceneAssetSource(ShaderResources                                      inShaders,
                                           std::function<AssetPtr(const Uuid &)>                load,
                                           std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                                           SceneMaterialCompilation                             compilation,
                                           SceneAssetSourceLimits                               inLimits)
            : shaders(std::move(inShaders)), loader(std::move(load)), capabilities(std::move(capabilities)), limits(inLimits)
        {
            if (!shaders.sources) {
                shaders.sources = std::make_shared<ShaderFileSystem>();
            }
            if (compilation == SceneMaterialCompilation::Asynchronous)
                compilerPool = std::make_unique<ThreadPool>(1);
        }

        SceneAssetSource::~SceneAssetSource()
        {
            programs.clear();
            if (compilerPool)
                compilerPool->WaitIdle();
        }

        uint64_t SceneAssetSource::CachedCpuPayloadBytes() const
        {
            return cachedBytes;
        }

        uint64_t SceneAssetSource::CurrentRigSerial()
        {
            const auto *rigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
            return rigSource ? rigSource->GetChangeSerial() : 0u;
        }

        uint64_t SceneAssetSource::Revision() const
        {
            return revision.load() + watchedSerial.load() + AssetManager::Get()->GetProductChangeSerial() + CurrentRigSerial();
        }

        void SceneAssetSource::MarkWatchedReload(const Uuid &id)
        {
            {
                std::lock_guard<std::mutex> lock(watchMutex);
                watchedDirty.insert(id);
            }
            ++watchedSerial;
        }

        bool SceneAssetSource::Invalidate(const Uuid &)
        {
            ++revision;
            return true;
        }

        std::optional<AABB> SceneAssetSource::MeshBounds(const Uuid &id) const
        {
            const auto found = bounds.find(id);
            return found == bounds.end() ? std::optional<AABB>{} : found->second;
        }

        void SceneAssetSource::Refresh()
        {
            const auto *rigSource  = Interface<ISkeletalRigSource>::Get()->GetApi();
            const auto  rigSerial  = rigSource ? rigSource->GetChangeSerial() : 0u;
            const bool  rigChanged = rigSource != lastRigSource || rigSerial != lastRigSerial;
            if (rigChanged) {
                skeletalCache.clear();
                skinBindings.PruneExpired();
                lastRigSource = rigSource;
                lastRigSerial = rigSerial;
                RecountPayloads();
            }
            const auto manual        = revision.load();
            const auto watched       = watchedSerial.load();
            const auto productSerial = AssetManager::Get()->GetProductChangeSerial();
            if (!rigChanged && manual == lastManualRevision && watched == lastWatchedSerial && productSerial == lastProductSerial) {
                return;
            }
            std::unordered_set<Uuid> watchedChanged;
            {
                std::lock_guard<std::mutex> lock(watchMutex);
                watchedChanged.swap(watchedDirty);
            }
            std::vector<Uuid> changed;
            if (manual == lastManualRevision && AssetManager::Get()->ConsumeProductChanges(lastProductSerial, changed)) {
                std::unordered_set<Uuid> changedAssets(changed.begin(), changed.end());
                changedAssets.insert(watchedChanged.begin(), watchedChanged.end());
                if (!changedAssets.empty()) {
                    // Propagate changed parent Material UUIDs to dependent MaterialInstance entries to fixed point.
                    bool propagated = true;
                    while (propagated) {
                        propagated = false;
                        for (const auto &[childId, parentId] : materialParents) {
                            if (changedAssets.contains(parentId) && changedAssets.insert(childId).second) {
                                propagated = true;
                            }
                        }
                    }
                    for (auto it = imageCache.begin(); it != imageCache.end();) {
                        if (changedAssets.contains(std::get<0>(it->first))) {
                            it = imageCache.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    // Keep derived material invalidations separate from source asset erasures so unrelated cache entries stay coherent.
                    std::unordered_set<Uuid> invalidatedMaterials(changedAssets.begin(), changedAssets.end());
                    for (auto it = materialCache.begin(); it != materialCache.end();) {
                        const auto &matId  = std::get<0>(it->first);
                        const bool  depHit = std::ranges::any_of(it->second.value->dependencies, [&](const auto &dep) {
                            return dep && changedAssets.contains(dep->resource.product);
                        });
                        if (changedAssets.contains(matId) || depHit) {
                            invalidatedMaterials.insert(matId);
                            it = materialCache.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    // Collect affected geometry tuples separately so untouched materialCache/materialParents/watches stay intact.
                    std::unordered_set<Uuid> affectedGeometry;
                    for (auto it = skeletalCache.begin(); it != skeletalCache.end();) {
                        const auto &meshId = std::get<0>(it->first);
                        const auto &matId  = std::get<1>(it->first);
                        const auto &skinId = std::get<2>(it->first);
                        const auto &rigId  = std::get<3>(it->first);
                        const bool  depHit =
                            it->second.value && it->second.value->geometry &&
                            std::ranges::any_of(it->second.value->geometry->payloads, [&](const auto &p) {
                                return p && invalidatedMaterials.contains(p->resource.product);
                            });
                        if (changedAssets.contains(meshId) || changedAssets.contains(skinId) || changedAssets.contains(rigId) ||
                            invalidatedMaterials.contains(matId) || depHit) {
                            affectedGeometry.insert(meshId);
                            affectedGeometry.insert(skinId);
                            affectedGeometry.insert(rigId);
                            it = skeletalCache.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    for (auto it = cache.begin(); it != cache.end();) {
                        const auto &meshId = std::get<0>(it->first);
                        const auto &matId  = std::get<1>(it->first);
                        const bool  depHit =
                            it->second.value && std::ranges::any_of(it->second.value->payloads, [&](const auto &p) {
                                return p && invalidatedMaterials.contains(p->resource.product);
                            });
                        if (changedAssets.contains(meshId) || affectedGeometry.contains(meshId) || invalidatedMaterials.contains(matId) || depHit) {
                            affectedGeometry.insert(meshId);
                            it = cache.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    // Second pass guarantees order-independent coherence when multiple entries share an affected mesh UUID.
                    if (!affectedGeometry.empty()) {
                        for (auto it = skeletalCache.begin(); it != skeletalCache.end();) {
                            if (affectedGeometry.contains(std::get<0>(it->first)) || affectedGeometry.contains(std::get<2>(it->first)) ||
                                affectedGeometry.contains(std::get<3>(it->first))) {
                                it = skeletalCache.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        for (auto it = cache.begin(); it != cache.end();) {
                            if (affectedGeometry.contains(std::get<0>(it->first))) {
                                it = cache.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    }
                    for (auto it = meshPayloads.begin(); it != meshPayloads.end();) {
                        const auto &meshId = std::get<0>(it->first);
                        it = (changedAssets.contains(meshId) || affectedGeometry.contains(meshId)) ? meshPayloads.erase(it) : std::next(it);
                    }
                    for (const auto &id : changedAssets) {
                        assets.erase(id);
                        materialParents.erase(id);
                        watches.erase(id);
                        bounds.erase(id);
                    }
                    for (const auto &id : affectedGeometry) {
                        assets.erase(id);
                        watches.erase(id);
                        bounds.erase(id);
                    }
                    skinBindings.PruneExpired();
                    RecountPayloads();
                }
                lastWatchedSerial = watched;
                loadedRevision    = manual + watched + lastProductSerial + lastRigSerial;
                return;
            }
            cache.clear();
            meshPayloads.clear();
            chargedArtifacts.clear();
            materialCache.clear();
            programs.clear();
            skeletalCache.clear();
            skinBindings.PruneExpired();
            imageCache.clear();
            assets.clear();
            materialParents.clear();
            watches.clear();
            bounds.clear();
            cachedBytes        = 0;
            pruneAssets        = false;
            lastManualRevision = manual;
            lastWatchedSerial  = watched;
            lastProductSerial  = AssetManager::Get()->GetProductChangeSerial();
            lastRigSource      = Interface<ISkeletalRigSource>::Get()->GetApi();
            lastRigSerial      = lastRigSource ? lastRigSource->GetChangeSerial() : 0u;
            loadedRevision     = manual + watched + lastProductSerial + lastRigSerial;
        }

        SceneResourceResult SceneAssetSource::ResolveMesh(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info)
        {
            return ResolveGeometry(id, overrideMaterial, info, false, false);
        }

        SceneResourceResult SceneAssetSource::ResolveInstancedMesh(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info)
        {
            return ResolveGeometry(id, overrideMaterial, info, false, true);
        }

        SceneMaterialResult SceneAssetSource::ResolveMaterial(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal)
        {
            ResolveScope resolving(*this);
            Refresh();
            return ResolveMaterialData(id, info, vertexMask, skeletal);
        }

        SceneImageResult SceneAssetSource::ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage usage)
        {
            ResolveScope resolving(*this);
            Refresh();
            const auto key = std::tuple{id, info.backend, info.deviceEpoch, usage};
            if (const auto found = imageCache.find(key); found != imageCache.end()) {
                found->second.used = Touch();
                return found->second.value;
            }
            if (limits.maxResourceEntries != 0 && imageCache.size() >= limits.maxResourceEntries) {
                return RendererError{.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Environment asset cache budget exceeded"};
            }
            const auto asset = Load(id);
            if (!asset || !(asset->GetType() == AssetTraits<Texture>::ASSET_TYPE)) {
                return LoadFailure(id, "Environment image asset type mismatch or missing asset");
            }
            if (asset->GetStatus() == AssetBase::Status::FAILED) {
                return InvalidSceneAsset("Environment image asset load failed");
            }
            if (!asset->IsLoaded()) {
                return {};
            }
            auto converted = ConvertSceneImage(*std::static_pointer_cast<Asset<Texture>>(asset), info, usage);
            if (const auto *error = std::get_if<RendererError>(&converted)) {
                return *error;
            }
            std::get<RenderResourcePayload>(converted).resource.revision = loadedRevision;
            auto                                            result       = std::make_shared<const RenderResourcePayload>(std::move(std::get<RenderResourcePayload>(converted)));
            uint64_t                                        bytes        = 0;
            std::unordered_set<const ShaderStageArtifact *> artifacts;
            if (!ReservePayload(*result, bytes, artifacts)) {
                return RendererError{.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Scene asset CPU byte budget exceeded"};
            }
            if (Revision() != loadedRevision)
                return {};
            cachedBytes += bytes;
            chargedArtifacts = std::move(artifacts);
            imageCache.emplace(key, CacheEntry<RenderResourcePayload>{result, Touch()});
            return result;
        }

        uint64_t SceneAssetSource::Touch()
        {
            if (useClock == std::numeric_limits<uint64_t>::max()) {
                std::vector<uint64_t *> uses;
                for (auto &[key, entry] : cache)
                    uses.push_back(&entry.used);
                for (auto &[key, entry] : materialCache)
                    uses.push_back(&entry.used);
                for (auto &[key, entry] : imageCache)
                    uses.push_back(&entry.used);
                for (auto &[key, entry] : skeletalCache)
                    uses.push_back(&entry.used);
                std::sort(uses.begin(), uses.end(), [](const auto *a, const auto *b) { return *a < *b; });
                useClock = 0;
                for (auto *use : uses)
                    *use = ++useClock;
            }
            return ++useClock;
        }

        bool SceneAssetSource::EvictOldest()
        {
            const auto older    = [](const auto &a, const auto &b) { return a.second.used < b.second.used; };
            const auto mesh     = std::min_element(cache.begin(), cache.end(), older);
            const auto material = std::min_element(materialCache.begin(), materialCache.end(), older);
            const auto image    = std::min_element(imageCache.begin(), imageCache.end(), older);
            const auto skeletal = std::min_element(skeletalCache.begin(), skeletalCache.end(), older);
            uint64_t   oldest   = std::numeric_limits<uint64_t>::max();
            int        winner   = -1;
            if (mesh != cache.end() && mesh->second.used <= oldest) {
                oldest = mesh->second.used;
                winner = 0;
            }
            if (material != materialCache.end() && material->second.used < oldest) {
                oldest = material->second.used;
                winner = 1;
            }
            if (image != imageCache.end() && image->second.used < oldest) {
                oldest = image->second.used;
                winner = 2;
            }
            if (skeletal != skeletalCache.end() && skeletal->second.used < oldest) {
                oldest = skeletal->second.used;
                winner = 3;
            }
            if (winner < 0)
                return false;
            if (winner == 0)
                cache.erase(mesh);
            else if (winner == 1)
                materialCache.erase(material);
            else if (winner == 2)
                imageCache.erase(image);
            else
                skeletalCache.erase(skeletal);
            pruneAssets = true;
            PruneUnusedMeshPayloads();
            RecountPayloads();
            return true;
        }

        void SceneAssetSource::PruneUnusedMeshPayloads()
        {
            std::unordered_set<const RenderResourcePayload *> retained;
            for (const auto &[key, entry] : cache)
                for (const auto &payload : entry.value->payloads)
                    retained.insert(payload.get());
            for (const auto &[key, entry] : skeletalCache)
                for (const auto &payload : entry.value->geometry->payloads)
                    retained.insert(payload.get());
            // Nested material resolution may evict tuples before the current mesh is installed.
            const auto removed = std::erase_if(meshPayloads, [&](const auto &entry) {
                return !retained.contains(entry.second.get()) &&
                       std::find(resolvingGeometry.begin(), resolvingGeometry.end(), std::get<0>(entry.first)) == resolvingGeometry.end();
            });
            pruneAssets |= removed != 0;
        }

        void SceneAssetSource::MeasurePayloads(const SceneMeshResources                        *candidate,
                                               uint64_t                                        &bytes,
                                               std::unordered_set<const ShaderStageArtifact *> &artifacts) const
        {
            bytes = 0;
            artifacts.clear();
            std::unordered_set<const RenderResourcePayload *> counted;
            const auto                                        add = [&](const auto &payload) {
                if (!counted.insert(&payload).second)
                    return;
                const auto size = RenderResourceCpuBytes(payload, &artifacts);
                bytes           = size > UINT64_MAX - bytes ? UINT64_MAX : bytes + size;
            };
            VisitPayloads(add);
            if (candidate)
                for (const auto &payload : candidate->payloads)
                    add(*payload);
        }

        void SceneAssetSource::RecountPayloads()
        {
            MeasurePayloads(nullptr, cachedBytes, chargedArtifacts);
        }

        bool SceneAssetSource::ReserveMesh(const SceneMeshResources                        &candidate,
                                           uint64_t                                        &bytes,
                                           std::unordered_set<const ShaderStageArtifact *> &artifacts)
        {
            do {
                MeasurePayloads(&candidate, bytes, artifacts);
                if (limits.maxCachedPayloadBytes == 0 || bytes <= limits.maxCachedPayloadBytes)
                    return true;
            } while (EvictOldest());
            return false;
        }

        bool SceneAssetSource::ReservePayload(const RenderResourcePayload                     &payload,
                                              uint64_t                                        &bytes,
                                              std::unordered_set<const ShaderStageArtifact *> &artifacts)
        {
            do {
                artifacts = chargedArtifacts;
                bytes     = RenderResourceCpuBytes(payload, &artifacts);
                if (limits.maxCachedPayloadBytes == 0 ||
                    (cachedBytes <= limits.maxCachedPayloadBytes && bytes <= limits.maxCachedPayloadBytes - cachedBytes))
                    return true;
            } while (EvictOldest());
            return false;
        }

        void SceneAssetSource::PruneAssets()
        {
            // Cache eviction releases only its own references; snapshots, uploads and frames retain their payloads.
            std::set<Uuid>    retained;
            std::vector<Uuid> pending;
            const auto        keep = [&](const Uuid &id) {
                if (assets.contains(id) && retained.insert(id).second)
                    pending.push_back(id);
            };
            VisitPayloads([&](const auto &payload) { keep(payload.resource.product); });
            for (const auto &[key, entry] : skeletalCache) {
                keep(std::get<2>(key));
            }
            while (!pending.empty()) {
                const auto id = pending.back();
                pending.pop_back();
                const auto &asset = assets.at(id);
                for (const auto &dependency : asset->GetDependencies())
                    keep(dependency);
                if (!asset->IsLoaded())
                    continue;
                if (asset->GetType() == AssetTraits<MaterialInstance>::ASSET_TYPE)
                    keep(std::static_pointer_cast<Asset<MaterialInstance>>(asset)->Data().material);
                else if (asset->GetType() == AssetTraits<Mesh>::ASSET_TYPE)
                    for (const auto &material : std::static_pointer_cast<Asset<Mesh>>(asset)->Data().materials)
                        keep(material);
            }
            std::erase_if(assets, [&](const auto &entry) {
                if (retained.contains(entry.first) ||
                    (entry.second && !entry.second->IsLoaded() && entry.second->GetStatus() != AssetBase::Status::FAILED))
                    return false;
                materialParents.erase(entry.first);
                watches.erase(entry.first);
                bounds.erase(entry.first);
                return true;
            });
            pruneAssets = false;
        }

        RendererError SceneAssetSource::LoadFailure(const Uuid &id, const char *message) const
        {
            if (limits.maxSceneAssets != 0 && !assets.contains(id) && assets.size() >= limits.maxSceneAssets)
                return {RendererErrorCode::OUT_OF_MEMORY, "Scene asset cache budget exceeded"};
            return InvalidSceneAsset(message);
        }

        AssetPtr SceneAssetSource::Load(const Uuid &id)
        {
            if (const auto found = assets.find(id); found != assets.end()) {
                return found->second;
            }
            if (limits.maxSceneAssets != 0 && assets.size() >= limits.maxSceneAssets)
                return {};
            auto result = loader(id);
            if (result) {
                assets.emplace(id, result);
                if (!watches.contains(id))
                    watches.emplace(id, std::make_unique<AssetWatch>(id, *this));
            }
            return result;
        }

    } // namespace detail

    std::shared_ptr<ISceneResourceSource> CreateSceneAssetSource(ShaderResources                                      shaders,
                                                                 std::function<AssetPtr(const Uuid &)>                loader,
                                                                 std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                                                                 SceneMaterialCompilation                             compilation,
                                                                 SceneAssetSourceLimits                               limits)
    {
        if (!shaders.sources) {
            shaders.sources = std::make_shared<ShaderFileSystem>();
        }
        if (!loader) {
            loader = [](const Uuid &id) { return AssetManager::Get()->LoadAsset(id); };
        }
        return std::make_shared<detail::SceneAssetSource>(std::move(shaders), std::move(loader), std::move(capabilities), compilation, limits);
    }

    std::shared_ptr<ISceneResourceSource> CreateSceneAssetSource(std::shared_ptr<ShaderFileSystem>                    files,
                                                                 std::function<AssetPtr(const Uuid &)>                loader,
                                                                 FileSystemPtr                                        products,
                                                                 std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                                                                 SceneMaterialCompilation                             compilation,
                                                                 SceneAssetSourceLimits                               limits)
    {
        ShaderResources shaders;
        shaders.mode     = products ? ShaderResourceMode::PRODUCTS : ShaderResourceMode::DEVELOPMENT;
        shaders.sources  = std::move(files);
        shaders.products = std::move(products);
        return CreateSceneAssetSource(std::move(shaders), std::move(loader), std::move(capabilities), compilation, limits);
    }
} // namespace sky::aurora
