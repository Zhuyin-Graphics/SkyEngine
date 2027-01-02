#include <aurora/adaptor/renderer/AssetResourceFeeder.h>

#include "AssetResourceFeederImpl.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>

namespace sky::aurora {

    namespace {

        bool DetectShaderInputs(const ShaderResources &s)
        {
            if (s.products) {
                return true;
            }
            if (!s.sources) {
                return false;
            }
            if (!s.sources->IncludeRoots().empty() || s.sources->BundleFingerprint() != 0u) {
                return true;
            }
            uint64_t hash = 0;
            return s.sources->FileHash("aurora/config/pipeline_variants.json", hash);
        }

        std::shared_ptr<const CpuPickableGeometry> ExtractPickableGeometry(const MeshGeometryData &mesh)
        {
            if (!mesh.IsValid() || mesh.lods.empty()) {
                return nullptr;
            }
            const RasterVertexAttribute *posAttr    = nullptr;
            const RasterVertexAttribute *normalAttr = nullptr;
            const RasterVertexAttribute *uvAttr     = nullptr;
            for (const auto &attr : mesh.attributes) {
                if (!posAttr && attr.semantic == "POSITION" && attr.semanticIndex == 0u && attr.format == Format::F_RGB32) {
                    posAttr = &attr;
                } else if (!normalAttr && attr.semantic == "NORMAL" && attr.semanticIndex == 0u && attr.format == Format::F_RGB32) {
                    normalAttr = &attr;
                } else if (!uvAttr && (attr.semantic == "TEXCOORD" || attr.semantic == "UV1") && attr.semanticIndex == 0u &&
                           attr.format == Format::F_RG32) {
                    uvAttr = &attr;
                }
            }
            if (!posAttr || static_cast<size_t>(posAttr->offset) + sizeof(Vector3) > mesh.vertexStride) {
                return nullptr;
            }
            auto out    = std::make_shared<CpuPickableGeometry>();
            out->bounds = mesh.bounds;
            out->positions.resize(mesh.vertexCount);
            for (uint32_t v = 0; v < mesh.vertexCount; ++v) {
                std::memcpy(&out->positions[v], mesh.vertexBytes.data() + static_cast<size_t>(v) * mesh.vertexStride + posAttr->offset,
                            sizeof(Vector3));
            }
            if (normalAttr && static_cast<size_t>(normalAttr->offset) + sizeof(Vector3) <= mesh.vertexStride) {
                out->normals.resize(mesh.vertexCount);
                bool allFinite = true;
                for (uint32_t v = 0; v < mesh.vertexCount; ++v) {
                    Vector3 n{};
                    std::memcpy(&n, mesh.vertexBytes.data() + static_cast<size_t>(v) * mesh.vertexStride + normalAttr->offset, sizeof(Vector3));
                    if (!std::isfinite(n.x) || !std::isfinite(n.y) || !std::isfinite(n.z)) {
                        allFinite = false;
                        break;
                    }
                    out->normals[v] = n;
                }
                if (!allFinite) {
                    out->normals.clear();
                }
            }
            if (uvAttr && static_cast<size_t>(uvAttr->offset) + sizeof(Vector2) <= mesh.vertexStride) {
                out->uvs.resize(mesh.vertexCount);
                bool allFinite = true;
                for (uint32_t v = 0; v < mesh.vertexCount; ++v) {
                    Vector2 uv{};
                    std::memcpy(&uv, mesh.vertexBytes.data() + static_cast<size_t>(v) * mesh.vertexStride + uvAttr->offset, sizeof(Vector2));
                    if (!std::isfinite(uv.x) || !std::isfinite(uv.y)) {
                        allFinite = false;
                        break;
                    }
                    out->uvs[v] = uv;
                }
                if (!allFinite) {
                    out->uvs.clear();
                }
            }
            const auto &lod0 = mesh.lods.front();
            out->indices.resize(lod0.indexCount);
            if (lod0.indexType == IndexType::U16) {
                for (uint32_t i = 0; i < lod0.indexCount; ++i) {
                    uint16_t idx = 0;
                    std::memcpy(&idx, mesh.indexBytes.data() + lod0.indexOffset + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(idx));
                    out->indices[i] = idx;
                }
            } else {
                std::memcpy(out->indices.data(), mesh.indexBytes.data() + lod0.indexOffset, static_cast<size_t>(lod0.indexCount) * sizeof(uint32_t));
            }
            out->subMeshes.reserve(lod0.subMeshes.size());
            for (const auto &sm : lod0.subMeshes) {
                out->subMeshes.push_back(CpuSubMeshRange{
                    .firstIndex   = sm.firstIndex,
                    .indexCount   = sm.indexCount,
                    .vertexOffset = sm.vertexOffset,
                    .materialSlot = sm.materialSlot,
                });
            }
            return out;
        }

        template <typename JobMapT>
        void CancelBulkJobMap(JobMapT &jobs)
        {
            for (const auto &[key, job] : jobs) {
                (void)key;
                if (job && job->cancelToken) {
                    job->cancelToken->Cancel();
                }
            }
            jobs.clear();
        }

        template <typename JobMapT>
        void CancelBulkJobsIf(JobMapT &jobs, const std::unordered_set<Uuid> &affected)
        {
            std::erase_if(jobs, [&](const auto &item) {
                if (!affected.contains(std::get<0>(item.first))) {
                    return false;
                }
                if (item.second && item.second->cancelToken) {
                    item.second->cancelToken->Cancel();
                }
                return true;
            });
        }

        template <typename ConvertedT, typename MetaT, typename JobMapT, typename KeyT, typename AssetPtrT, typename ConvertFn>
        std::optional<std::variant<RendererError, ConvertedT>>
        PollOrScheduleBulkJob(JobMapT                                       &jobs,
                              const KeyT                                    &key,
                              const AssetPtrT                               &asset,
                              uint64_t                                       spanOff,
                              uint64_t                                       spanSize,
                              const char                                    *incompleteMessage,
                              const std::shared_ptr<std::atomic<uint64_t>>  &completionSerial,
                              ConvertFn                                    &&convertFn,
                              MetaT                                         &outMeta)
        {
            auto jobIt = jobs.find(key);
            if (jobIt != jobs.end() && jobIt->second->assetInstance != asset->GetInstanceId()) {
                if (jobIt->second->cancelToken) {
                    jobIt->second->cancelToken->Cancel();
                }
                jobs.erase(jobIt);
                jobIt = jobs.end();
            }
            if (jobIt == jobs.end()) {
                auto job           = std::make_shared<AssetResourceFeeder::Impl::PendingBulkJob<ConvertedT, MetaT>>();
                job->assetInstance = asset->GetInstanceId();
                job->cancelToken   = std::make_shared<BulkReadToken>();
                jobs.emplace(key, job);
                asset->ReadBulkAsync(
                    spanOff, spanSize,
                    [job, spanSize, incompleteMessage, completionSerial, convert = std::forward<ConvertFn>(convertFn)](std::vector<uint8_t> bytes) {
                        if (job->cancelToken && job->cancelToken->IsCancelled()) {
                            job->ready.store(true, std::memory_order_release);
                            return;
                        }
                        if (bytes.size() != spanSize) {
                            job->result = detail::InvalidSceneAsset(incompleteMessage);
                        } else {
                            job->result = convert(bytes, job->meta);
                        }
                        job->ready.store(true, std::memory_order_release);
                        completionSerial->fetch_add(1u, std::memory_order_release);
                    },
                    job->cancelToken);
                return std::nullopt;
            }
            if (!jobIt->second->ready.load(std::memory_order_acquire)) {
                return std::nullopt;
            }
            auto converted = std::move(jobIt->second->result);
            outMeta        = std::move(jobIt->second->meta);
            jobs.erase(jobIt);
            return converted;
        }

    } // namespace

    AssetResourceFeeder::Impl::Impl(std::shared_ptr<RenderResourceHost>                  hostIn,
                                    ShaderResources                                      shadersIn,
                                    std::function<AssetPtr(const Uuid &)>                loaderIn,
                                    std::shared_ptr<const SceneMaterialCapabilitySource> capabilitiesIn,
                                    SceneMaterialCompilation                             compilation)
        : host(std::move(hostIn)),
          shaders(std::move(shadersIn)),
          hasShaderResources(DetectShaderInputs(shaders)),
          loader(std::move(loaderIn)),
          capabilities(std::move(capabilitiesIn)),
          asyncMode(compilation == SceneMaterialCompilation::Asynchronous)
    {
        if (!shaders.sources) {
            shaders.sources = std::make_shared<ShaderFileSystem>();
        }
        if (!loader) {
            loader = [](const Uuid &id) { return AssetManager::Get()->LoadAsset(id); };
        }
        if (asyncMode) {
            compilerPool = std::make_unique<ThreadPool>(1);
        }
    }

    AssetResourceFeeder::Impl::~Impl()
    {
        CancelAllPendingBulkLocked();
        programs.clear();
        if (compilerPool) {
            compilerPool->WaitIdle();
        }
        watches.clear();
    }

    void AssetResourceFeeder::Impl::CancelAllPendingBulkLocked()
    {
        CancelBulkJobMap(pendingMeshJobs);
        CancelBulkJobMap(pendingTextureJobs);
    }

    uint64_t AssetResourceFeeder::Impl::CurrentRigSerial()
    {
        const auto *rigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
        return rigSource ? rigSource->GetChangeSerial() : 0u;
    }

    bool AssetResourceFeeder::Impl::HasShaderInputs() const
    {
        return hasShaderResources || DetectShaderInputs(shaders);
    }

    uint64_t AssetResourceFeeder::Impl::Revision() const
    {
        return sourceRevision.load(std::memory_order_acquire) + manualSerial.load(std::memory_order_acquire) +
               watchedSerial.load(std::memory_order_acquire) + asyncCompletionSerial->load(std::memory_order_acquire) +
               AssetManager::Get()->GetProductChangeSerial() + CurrentRigSerial();
    }

    void AssetResourceFeeder::Impl::MarkWatchedDirty(const Uuid &id)
    {
        if (!id) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(watchMutex);
            watchedDirty.insert(id);
        }
        watchedSerial.fetch_add(1u, std::memory_order_release);
    }

    void AssetResourceFeeder::Impl::Invalidate(const Uuid &assetId)
    {
        if (!assetId) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(watchMutex);
            manualDirty.insert(assetId);
        }
        manualSerial.fetch_add(1u, std::memory_order_release);
    }

    AssetPtr AssetResourceFeeder::Impl::LoadAssetLocked(const Uuid &id)
    {
        if (const auto found = assets.find(id); found != assets.end()) {
            if (!asyncMode && found->second && found->second->GetStatus() == AssetBase::Status::LOADING) {
                found->second->BlockUntilLoaded();
            }
            return found->second;
        }
        auto result = loader ? loader(id) : AssetPtr{};
        if (result) {
            if (!asyncMode && result->GetStatus() == AssetBase::Status::LOADING) {
                result->BlockUntilLoaded();
            }
            assets.emplace(id, result);
            if (!watches.contains(id)) {
                watches.emplace(id, std::make_unique<AssetWatch>(id, *this));
            }
            if (asyncMode && !result->IsLoaded()) {
                result->AddCompletionCallback([cs = asyncCompletionSerial]() { cs->fetch_add(1u, std::memory_order_release); });
            }
        }
        return result;
    }

    void AssetResourceFeeder::Impl::ApplyTargetedInvalidationsLocked(const std::unordered_set<Uuid> &roots)
    {
        if (roots.empty()) {
            return;
        }
        std::unordered_set<Uuid> affected = roots;
        bool                     changed  = true;
        while (changed) {
            changed = false;
            for (const auto &[childId, parentId] : materialParents) {
                if (affected.contains(parentId) && affected.insert(childId).second) {
                    changed = true;
                }
            }
            for (const auto &[matId, texSet] : materialTextureDeps) {
                if (!affected.contains(matId)) {
                    for (const auto &texId : texSet) {
                        if (affected.contains(texId)) {
                            affected.insert(matId);
                            changed = true;
                            break;
                        }
                    }
                }
            }
        }

        for (auto &[key, entry] : meshProxies) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
                entry.reloadError.reset();
            }
        }
        for (auto &[key, entry] : textureProxies) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
                entry.reloadError.reset();
            }
        }
        for (auto &[key, entry] : compiledMaterials) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
                entry.reloadError.reset();
            }
        }

        CancelBulkJobsIf(pendingMeshJobs, affected);
        CancelBulkJobsIf(pendingTextureJobs, affected);

        for (auto &[key, entry] : sceneMeshCache) {
            const auto &meshId = std::get<0>(key);
            const auto &matId  = std::get<1>(key);
            if (affected.contains(meshId) || affected.contains(matId)) {
                entry.dirty = true;
                continue;
            }
            if (entry.value) {
                for (const auto &part : entry.value->parts) {
                    if (affected.contains(part.material.resource.product)) {
                        entry.dirty = true;
                        break;
                    }
                }
            }
        }

        std::unordered_set<Uuid> skeletalAssetWrappersToRefresh;
        for (auto &[key, entry] : skeletalCache) {
            const auto &meshId = std::get<0>(key);
            const auto &matId  = std::get<1>(key);
            const auto &skinId = std::get<2>(key);
            const auto &rigId  = std::get<3>(key);
            bool        hit    = affected.contains(meshId) || affected.contains(matId) || affected.contains(skinId) || affected.contains(rigId);
            if (!hit && entry.value && entry.value->geometry) {
                for (const auto &part : entry.value->geometry->parts) {
                    if (affected.contains(part.material.resource.product)) {
                        hit = true;
                        break;
                    }
                }
            }
            if (hit) {
                entry.dirty = true;
                skeletalAssetWrappersToRefresh.insert(meshId);
                skeletalAssetWrappersToRefresh.insert(skinId);
            }
        }

        bool invalidatePrograms = false;
        for (const auto &rootId : roots) {
            const bool isBaseMaterial =
                std::ranges::any_of(compiledMaterials,
                                    [&](const auto &item) { return std::get<0>(item.first) == rootId && !item.second.isInstance; }) ||
                std::ranges::any_of(materialParents, [&](const auto &item) { return item.second == rootId; }) ||
                ([&]() {
                    const auto assetIt = assets.find(rootId);
                    return assetIt != assets.end() && assetIt->second && assetIt->second->GetType() == AssetTraits<Material>::ASSET_TYPE;
                }());
            if (isBaseMaterial) {
                invalidatePrograms = true;
                break;
            }
        }
        if (invalidatePrograms) {
            programs.clear();
        }

        for (const auto &id : affected) {
            assets.erase(id);
        }
        for (const auto &id : skeletalAssetWrappersToRefresh) {
            assets.erase(id);
        }
        skinBindings.PruneExpired();
    }

    void AssetResourceFeeder::Impl::ReloadDirtyCachesLocked()
    {
        if (!host || host->IsClosed()) {
            return;
        }
        // Reload in dependency order: textures -> meshes -> compiled materials.
        std::vector<TextureCacheKey> dirtyTextures;
        for (const auto &[key, entry] : textureProxies) {
            if (entry.dirty) {
                dirtyTextures.push_back(key);
            }
        }
        for (const auto &key : dirtyTextures) {
            const auto it = textureProxies.find(key);
            if (it != textureProxies.end() && it->second.dirty) {
                (void)AcquireTextureLocked(std::get<0>(key), it->second.info, it->second.usage);
            }
        }

        std::vector<MeshCacheKey> dirtyMeshes;
        for (const auto &[key, entry] : meshProxies) {
            if (entry.dirty) {
                dirtyMeshes.push_back(key);
            }
        }
        for (const auto &key : dirtyMeshes) {
            const auto it = meshProxies.find(key);
            if (it != meshProxies.end() && it->second.dirty) {
                (void)AcquireMeshLocked(std::get<0>(key), it->second.info, false, false);
            }
        }

        std::vector<CompiledMaterialKey> dirtyCompiled;
        for (const auto &[key, entry] : compiledMaterials) {
            if (entry.dirty) {
                dirtyCompiled.push_back(key);
            }
        }
        for (const auto &key : dirtyCompiled) {
            const auto it = compiledMaterials.find(key);
            if (it != compiledMaterials.end() && it->second.dirty) {
                (void)ResolveMaterialLocked(std::get<0>(key), it->second.info, it->second.vertexMask, it->second.skeletal);
            }
        }
    }

    void AssetResourceFeeder::Impl::RefreshLocked()
    {
        const auto *rigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
        const auto  rigSerial = rigSource ? rigSource->GetChangeSerial() : 0u;
        if (rigSource != lastRigSource) {
            skeletalCache.clear();
            skinBindings.PruneExpired();
            lastRigSource = rigSource;
            if (rigSerial == lastRigSerial) {
                sourceRevision.fetch_add(1u, std::memory_order_release);
            }
            lastRigSerial = rigSerial;
        } else if (rigSerial != lastRigSerial) {
            lastRigSerial = rigSerial;
            skinBindings.PruneExpired();
            if (rigSource) {
                for (auto &[key, entry] : skeletalCache) {
                    if (!entry.dirty && entry.value) {
                        const auto              &rigId   = std::get<3>(key);
                        const auto               rig     = rigSource->ResolveRig(rigId);
                        const SkeletalRigVersion current = {rigId, rig.version.generation, rig.version.revision, rig.targetLayout.signature};
                        if (rig.state != SkeletalPoseState::Ready || !(current == entry.value->skeleton)) {
                            entry.dirty = true;
                            assets.erase(std::get<0>(key));
                            assets.erase(std::get<2>(key));
                        }
                    }
                }
            } else {
                skeletalCache.clear();
            }
        }

        const uint64_t curManual  = manualSerial.load(std::memory_order_acquire);
        const uint64_t curWatched = watchedSerial.load(std::memory_order_acquire);
        const uint64_t curProduct = AssetManager::Get()->GetProductChangeSerial();
        if (curManual != lastManualSerial || curWatched != lastWatchedSerial || curProduct != lastProductSerial) {
            std::unordered_set<Uuid> dirtyRoots;
            {
                std::lock_guard<std::mutex> lock(watchMutex);
                dirtyRoots.merge(manualDirty);
                dirtyRoots.merge(watchedDirty);
                manualDirty.clear();
                watchedDirty.clear();
            }
            std::vector<Uuid> productChanged;
            std::vector<Uuid> directChanged;
            if (AssetManager::Get()->ConsumeProductChanges(lastProductSerial, productChanged, &directChanged)) {
                dirtyRoots.insert(directChanged.begin(), directChanged.end());
                if (!dirtyRoots.empty()) {
                    ApplyTargetedInvalidationsLocked(dirtyRoots);
                    ++dirtyEpoch;
                }
            } else {
                // Ring buffer overflow fallback: mark cached proxies dirty in place without dropping logical handles.
                CancelAllPendingBulkLocked();
                for (auto &[k, e] : meshProxies) {
                    e.dirty = true;
                    e.reloadError.reset();
                }
                for (auto &[k, e] : textureProxies) {
                    e.dirty = true;
                    e.reloadError.reset();
                }
                for (auto &[k, e] : compiledMaterials) {
                    e.dirty = true;
                    e.reloadError.reset();
                }
                for (auto &[k, e] : sceneMeshCache) {
                    e.dirty = true;
                }
                for (auto &[k, e] : skeletalCache) {
                    e.dirty = true;
                }
                programs.clear();
                assets.clear();
                skinBindings.PruneExpired();
                lastProductSerial = AssetManager::Get()->GetProductChangeSerial();
                ++dirtyEpoch;
            }
            lastManualSerial  = curManual;
            lastWatchedSerial = curWatched;
        }

        const uint64_t curAsync = asyncCompletionSerial->load(std::memory_order_acquire);
        if (curAsync != lastAsyncCompletionSerial) {
            lastAsyncCompletionSerial = curAsync;
            ++dirtyEpoch;
        }

        if (dirtyEpoch != lastReloadedEpoch) {
            lastReloadedEpoch = dirtyEpoch;
            ReloadDirtyCachesLocked();
        }
    }

    void AssetResourceFeeder::Impl::Refresh()
    {
        std::lock_guard<std::mutex> lock(mutex);
        RefreshLocked();
    }

    std::variant<std::monostate, RendererError, AssetResourceFeeder::Impl::CachedMeshEntry *>
    AssetResourceFeeder::Impl::AcquireMeshLocked(const Uuid &id, const RendererInfo &info, bool checkSkinMode, bool expectedSkeletal)
    {
        if (!id) {
            return detail::InvalidSceneAsset("Scene mesh requires an explicit asset");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }
        const MeshCacheKey key{id, info.backend};
        const auto         existingIt = meshProxies.find(key);
        if (existingIt != meshProxies.end() && !existingIt->second.dirty) {
            if (const auto assetIt = assets.find(id);
                assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                assetIt->second->GetType() == AssetTraits<Mesh>::ASSET_TYPE) {
                const auto   meshAsset = std::static_pointer_cast<Asset<Mesh>>(assetIt->second);
                const size_t subCount  = std::max<size_t>(1u, meshAsset->Data().subMeshes.size());
                if (assetIt->second->GetRevision() != existingIt->second.assetRevision ||
                    (!existingIt->second.reloadError && subCount != existingIt->second.subMeshCount)) {
                    existingIt->second.dirty = true;
                    existingIt->second.reloadError.reset();
                }
            }
            if (!existingIt->second.dirty) {
                if (existingIt->second.reloadError) {
                    return *existingIt->second.reloadError;
                }
                if (checkSkinMode && existingIt->second.hasSkinInputs != expectedSkeletal) {
                    return RendererError{RendererErrorCode::UNSUPPORTED, "Mesh influence layout does not match the component pose mode"};
                }
                return &existingIt->second;
            }
        }

        uint64_t   loadedAssetRev = existingIt != meshProxies.end() ? existingIt->second.assetRevision : 0u;
        const auto failReload     = [&](RendererError err) -> RendererError {
            bounds.erase(id);
            if (existingIt != meshProxies.end()) {
                existingIt->second.dirty         = false;
                existingIt->second.reloadError   = err;
                existingIt->second.assetRevision = loadedAssetRev;
            }
            return err;
        };

        const auto asset = LoadAssetLocked(id);
        if (!asset) {
            return failReload(detail::InvalidSceneAsset("Scene mesh asset could not be loaded"));
        }
        loadedAssetRev = asset->GetRevision();
        if (!(asset->GetType() == AssetTraits<Mesh>::ASSET_TYPE)) {
            return failReload(detail::InvalidSceneAsset("Scene mesh asset type mismatch"));
        }
        if (asset->GetStatus() == AssetBase::Status::FAILED) {
            return failReload(detail::InvalidSceneAsset("Scene mesh asset load failed"));
        }
        if (!asset->IsLoaded()) {
            return std::monostate{};
        }
        const auto meshAsset = std::static_pointer_cast<Asset<Mesh>>(asset);
        if (checkSkinMode && meshAsset->Data().HasSkinInputs() != expectedSkeletal) {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Mesh influence layout does not match the component pose mode"};
        }

        std::vector<float>                            lodDistances;
        std::variant<RendererError, MeshGeometryData> converted;
        if (asyncMode) {
            bool          needsBulk = false;
            uint64_t      spanOff   = 0;
            uint64_t      spanSize  = 0;
            RendererError spanErr;
            if (!detail::ComputeSceneMeshBulkSpan(*meshAsset, info, needsBulk, spanOff, spanSize, spanErr)) {
                return failReload(spanErr);
            }
            if (!needsBulk) {
                converted = detail::ConvertSceneMeshGeometryWithBulk(*meshAsset, info, {}, 0, &lodDistances);
            } else {
                auto polled = PollOrScheduleBulkJob<MeshGeometryData, std::vector<float>>(
                    pendingMeshJobs, key, meshAsset, spanOff, spanSize, "Scene mesh bulk read is incomplete", asyncCompletionSerial,
                    [meshAsset, info, spanOff](std::span<const uint8_t> bytes, std::vector<float> &outLods) {
                        return detail::ConvertSceneMeshGeometryWithBulk(*meshAsset, info, bytes, spanOff, &outLods);
                    },
                    lodDistances);
                if (!polled) {
                    return std::monostate{};
                }
                converted = std::move(*polled);
            }
        } else {
            converted = ConvertSceneMeshGeometry(*meshAsset, info, &lodDistances);
        }
        if (const auto *error = std::get_if<RendererError>(&converted)) {
            return failReload(*error);
        }
        auto geom = std::get<MeshGeometryData>(std::move(converted));

        const auto               &data        = meshAsset->Data();
        const VertexSemanticMask  mask        = geom.semanticMask;
        const uint32_t            subMeshCnt  = static_cast<uint32_t>(std::max<size_t>(1u, data.subMeshes.size()));
        const AABB                assetBounds = data.bounds.ToAABB();
        std::vector<uint32_t>     materialSlots;
        materialSlots.reserve(data.subMeshes.size());
        for (const auto &sm : data.subMeshes) {
            materialSlots.push_back(sm.materialIndex);
        }

        std::weak_ptr<Asset<Mesh>> weakMesh  = meshAsset;
        auto                       cpuLoader = [weakMesh, info]() -> std::shared_ptr<const CpuPickableGeometry> {
            const auto locked = weakMesh.lock();
            if (!locked || !locked->IsLoaded()) {
                return nullptr;
            }
            auto rebuilt = ConvertSceneMeshGeometry(*locked, info);
            const auto *g = std::get_if<MeshGeometryData>(&rebuilt);
            return g ? ExtractPickableGeometry(*g) : nullptr;
        };

        const uint64_t rawAssetRev = meshAsset->GetRevision();
        const uint64_t assetRev    = rawAssetRev ? rawAssetRev : 1u;
        if (existingIt != meshProxies.end()) {
            auto          &entry   = existingIt->second;
            const uint64_t nextRev = (assetRev > entry.revision) ? assetRev : (entry.revision + 1u);
            const auto     hr      = host->HotReloadMesh(entry.proxy, std::move(geom), nextRev, std::move(lodDistances), std::move(cpuLoader));
            if (const auto *err = std::get_if<FrameError>(&hr)) {
                return failReload(RendererError{RendererErrorCode::INTERNAL_ERROR, err->message});
            }
            bounds[id]                 = assetBounds;
            entry.revision             = nextRev;
            entry.assetRevision        = rawAssetRev;
            entry.info                 = info;
            entry.semanticMask         = mask;
            entry.subMeshCount         = subMeshCnt;
            entry.hasSkinInputs        = data.HasSkinInputs();
            entry.subMeshMaterialSlots = std::move(materialSlots);
            entry.materials            = data.materials;
            entry.bounds               = assetBounds;
            entry.dirty                = false;
            entry.reloadError.reset();
            trackedRevisions[id]       = rawAssetRev;
            return &entry;
        }

        auto proxy = host->CreateMeshWithMetadata(std::move(geom), id, assetRev, 1u, std::move(lodDistances), std::move(cpuLoader));
        if (!proxy.IsValid()) {
            return failReload(RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderMesh proxy"});
        }
        bounds[id] = assetBounds;
        CachedMeshEntry entry;
        entry.proxy                = std::move(proxy);
        entry.revision             = assetRev;
        entry.assetRevision        = rawAssetRev;
        entry.info                 = info;
        entry.semanticMask         = mask;
        entry.subMeshCount         = subMeshCnt;
        entry.hasSkinInputs        = data.HasSkinInputs();
        entry.subMeshMaterialSlots = std::move(materialSlots);
        entry.materials            = data.materials;
        entry.bounds               = assetBounds;
        entry.dirty                = false;
        trackedRevisions[id]       = rawAssetRev;
        const auto [it, inserted]  = meshProxies.emplace(key, std::move(entry));
        return &it->second;
    }

    std::variant<std::monostate, RendererError, AssetResourceFeeder::Impl::CachedTextureEntry *>
    AssetResourceFeeder::Impl::AcquireTextureLocked(const Uuid &id, const RendererInfo &info, SceneImageUsage usage)
    {
        if (!id) {
            return detail::InvalidSceneAsset("Scene image requires an explicit asset");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }
        const TextureCacheKey key{id, info.backend, usage};
        const auto            existingIt = textureProxies.find(key);
        if (existingIt != textureProxies.end() && !existingIt->second.dirty) {
            if (const auto assetIt = assets.find(id); assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                                                      assetIt->second->GetRevision() != existingIt->second.assetRevision) {
                existingIt->second.dirty = true;
                existingIt->second.reloadError.reset();
            } else if (existingIt->second.reloadError) {
                return *existingIt->second.reloadError;
            } else {
                return &existingIt->second;
            }
        }

        uint64_t   loadedAssetRev = existingIt != textureProxies.end() ? existingIt->second.assetRevision : 0u;
        const auto failReload     = [&](RendererError err) -> RendererError {
            if (existingIt != textureProxies.end()) {
                existingIt->second.dirty         = false;
                existingIt->second.reloadError   = err;
                existingIt->second.assetRevision = loadedAssetRev;
            }
            return err;
        };

        const auto asset = LoadAssetLocked(id);
        if (!asset) {
            return failReload(detail::InvalidSceneAsset("Scene image asset type mismatch or missing asset"));
        }
        loadedAssetRev = asset->GetRevision();
        if (!(asset->GetType() == AssetTraits<Texture>::ASSET_TYPE)) {
            return failReload(detail::InvalidSceneAsset("Scene image asset type mismatch or missing asset"));
        }
        if (asset->GetStatus() == AssetBase::Status::FAILED) {
            return failReload(detail::InvalidSceneAsset("Scene image asset load failed"));
        }
        if (!asset->IsLoaded()) {
            return std::monostate{};
        }

        const auto                                      texAsset = std::static_pointer_cast<Asset<Texture>>(asset);
        RenderImageLayout                               layout;
        std::variant<RendererError, DecodedTextureData> converted;
        if (asyncMode) {
            bool          needsBulk = false;
            uint64_t      spanOff   = 0;
            uint64_t      spanSize  = 0;
            RendererError spanErr;
            if (!detail::ComputeSceneImageBulkSpan(*texAsset, info, usage, needsBulk, spanOff, spanSize, spanErr)) {
                return failReload(spanErr);
            }
            if (!needsBulk) {
                converted = detail::ConvertSceneTextureDataWithBulk(*texAsset, info, usage, {}, 0, &layout);
            } else {
                auto polled = PollOrScheduleBulkJob<DecodedTextureData, RenderImageLayout>(
                    pendingTextureJobs, key, texAsset, spanOff, spanSize, "Environment mip bulk read is incomplete", asyncCompletionSerial,
                    [texAsset, info, usage, spanOff](std::span<const uint8_t> bytes, RenderImageLayout &outLayout) {
                        return detail::ConvertSceneTextureDataWithBulk(*texAsset, info, usage, bytes, spanOff, &outLayout);
                    },
                    layout);
                if (!polled) {
                    return std::monostate{};
                }
                converted = std::move(*polled);
            }
        } else {
            converted = ConvertSceneTextureData(*texAsset, info, usage, &layout);
        }
        if (const auto *error = std::get_if<RendererError>(&converted)) {
            return failReload(*error);
        }
        auto           decoded      = std::get<DecodedTextureData>(std::move(converted));
        const uint64_t rawAssetRev  = texAsset->GetRevision();
        const uint64_t assetRev     = rawAssetRev ? rawAssetRev : 1u;
        const uint64_t usageVariant = usage == SceneImageUsage::ENVIRONMENT ? 2u : 3u;

        if (existingIt != textureProxies.end()) {
            auto          &entry   = existingIt->second;
            const uint64_t nextRev = (assetRev > entry.revision) ? assetRev : (entry.revision + 1u);
            const auto     hr      = host->HotReloadTexture(entry.proxy, std::move(decoded), nextRev);
            if (const auto *err = std::get_if<FrameError>(&hr)) {
                return failReload(RendererError{RendererErrorCode::INTERNAL_ERROR, err->message});
            }
            entry.revision       = nextRev;
            entry.assetRevision  = rawAssetRev;
            entry.info           = info;
            entry.usage          = usage;
            entry.layout         = layout;
            entry.dirty          = false;
            entry.reloadError.reset();
            trackedRevisions[id] = rawAssetRev;
            return &entry;
        }

        auto proxy = host->CreateTextureWithMetadata(std::move(decoded), id, assetRev, usageVariant);
        if (!proxy.IsValid()) {
            return failReload(RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderTexture proxy"});
        }
        CachedTextureEntry entry;
        entry.proxy               = std::move(proxy);
        entry.revision            = assetRev;
        entry.assetRevision       = rawAssetRev;
        entry.info                = info;
        entry.usage               = usage;
        entry.layout              = layout;
        entry.dirty               = false;
        trackedRevisions[id]      = rawAssetRev;
        const auto [it, inserted] = textureProxies.emplace(key, std::move(entry));
        return &it->second;
    }

    // --- Public AssetResourceFeeder API ---

    AssetResourceFeeder::AssetResourceFeeder(std::shared_ptr<RenderResourceHost>                  host,
                                             ShaderResources                                      shaders,
                                             std::function<AssetPtr(const Uuid &)>                loader,
                                             std::shared_ptr<const SceneMaterialCapabilitySource> capabilities,
                                             SceneMaterialCompilation                             compilation)
        : impl(std::make_unique<Impl>(std::move(host), std::move(shaders), std::move(loader), std::move(capabilities), compilation))
    {
    }

    AssetResourceFeeder::~AssetResourceFeeder() = default;

    void AssetResourceFeeder::Invalidate(const Uuid &assetId)
    {
        impl->Invalidate(assetId);
    }

    void AssetResourceFeeder::Refresh()
    {
        impl->Refresh();
    }

    uint64_t AssetResourceFeeder::GetTrackedRevision(const Uuid &assetId) const noexcept
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        const auto                  it = impl->trackedRevisions.find(assetId);
        return it != impl->trackedRevisions.end() ? it->second : 0u;
    }

    size_t AssetResourceFeeder::GetCachedMeshCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        return impl->meshProxies.size();
    }

    size_t AssetResourceFeeder::GetCachedTextureCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        return impl->textureProxies.size();
    }

    size_t AssetResourceFeeder::GetCachedMaterialCount() const noexcept
    {
        std::lock_guard<std::mutex>    lock(impl->mutex);
        std::set<std::pair<Uuid, API>> unique;
        for (const auto &[key, entry] : impl->compiledMaterials) {
            if (!entry.isInstance) {
                unique.emplace(std::get<0>(key), std::get<1>(key));
            }
        }
        return unique.size();
    }

    size_t AssetResourceFeeder::GetCachedMaterialInstanceCount() const noexcept
    {
        std::lock_guard<std::mutex>    lock(impl->mutex);
        std::set<std::pair<Uuid, API>> unique;
        for (const auto &[key, entry] : impl->compiledMaterials) {
            if (entry.isInstance) {
                unique.emplace(std::get<0>(key), std::get<1>(key));
            }
        }
        return unique.size();
    }

    std::shared_ptr<RenderResourceHost> AssetResourceFeeder::GetResourceHost() const noexcept
    {
        return impl->host;
    }

    uint64_t AssetResourceFeeder::Revision() const
    {
        return impl->Revision();
    }

    std::optional<AABB> AssetResourceFeeder::MeshBounds(const Uuid &id) const
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        const auto                  found = impl->bounds.find(id);
        return found == impl->bounds.end() ? std::optional<AABB>{} : found->second;
    }

    SceneResourceResult AssetResourceFeeder::ResolveMesh(const Uuid &mesh, const Uuid &material, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->RefreshLocked();
        return impl->ResolveGeometryLocked(mesh, material, info, false, false);
    }

    SceneResourceResult AssetResourceFeeder::ResolveInstancedMesh(const Uuid &mesh, const Uuid &material, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->RefreshLocked();
        return impl->ResolveGeometryLocked(mesh, material, info, false, true);
    }

    SceneMeshGeometryResult AssetResourceFeeder::ResolveMeshGeometry(const Uuid &mesh, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->RefreshLocked();
        auto res = impl->AcquireMeshLocked(mesh, info, false, false);
        if (std::holds_alternative<std::monostate>(res)) {
            return {};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        const auto &entry = *std::get<Impl::CachedMeshEntry *>(res);
        return SceneMeshGeometryHandle{.mesh = entry.proxy, .revision = entry.revision};
    }

    SceneMaterialResult AssetResourceFeeder::ResolveMaterial(const Uuid &id, RendererInfo info, VertexSemanticMask vertexMask, bool skeletal)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->RefreshLocked();
        return impl->ResolveMaterialLocked(id, info, vertexMask, skeletal);
    }

    SceneSkeletalResult
    AssetResourceFeeder::ResolveSkeletal(const Uuid &mesh, const Uuid &material, const Uuid &skin, const Uuid &skeleton, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->RefreshLocked();
        return impl->ResolveSkeletalLocked(mesh, material, skin, skeleton, info);
    }

    SceneImageResult AssetResourceFeeder::ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage usage)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->RefreshLocked();
        auto res = impl->AcquireTextureLocked(id, info, usage);
        if (std::holds_alternative<std::monostate>(res)) {
            return {};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        const auto    &entry        = *std::get<Impl::CachedTextureEntry *>(res);
        const uint64_t usageVariant = usage == SceneImageUsage::ENVIRONMENT ? 2u : 3u;
        return std::make_shared<const SceneImageResources>(SceneImageResources{
            .resource = RenderResourceKey{id, entry.revision, usageVariant},
            .layout   = entry.layout,
            .texture  = entry.proxy,
        });
    }

} // namespace sky::aurora
