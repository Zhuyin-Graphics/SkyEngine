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
            if (!mesh.IsValid()) {
                return nullptr;
            }
            const RasterVertexAttribute *posAttr = nullptr;
            for (const auto &attr : mesh.attributes) {
                if (attr.semantic == "POSITION" && attr.semanticIndex == 0u && attr.format == Format::F_RGB32) {
                    posAttr = &attr;
                    break;
                }
            }
            if (!posAttr) {
                return nullptr;
            }
            auto out = std::make_shared<CpuPickableGeometry>();
            out->bounds = mesh.bounds;
            out->positions.resize(mesh.vertexCount);
            for (uint32_t v = 0; v < mesh.vertexCount; ++v) {
                std::memcpy(&out->positions[v], mesh.vertexBytes.data() + static_cast<size_t>(v) * mesh.vertexStride + posAttr->offset,
                            sizeof(Vector3));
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

        void ApplyScalarOverrideToProxy(RenderMaterialInstance &proxy, const MaterialInstanceValueOverride &ov)
        {
            const Name name(ov.name.c_str());
            std::visit(
                [&](const auto &v) {
                    using T = std::decay_t<decltype(v)>;
                    if constexpr (std::is_same_v<T, float>) {
                        (void)proxy.SetFloat(name, v);
                    } else if constexpr (std::is_same_v<T, Vector2>) {
                        (void)proxy.SetVector(name, Vector4{v.x, v.y, 0.f, 0.f});
                    } else if constexpr (std::is_same_v<T, Vector3>) {
                        (void)proxy.SetVector(name, Vector4{v.x, v.y, v.z, 0.f});
                    } else if constexpr (std::is_same_v<T, Vector4>) {
                        (void)proxy.SetVector(name, v);
                    } else if constexpr (std::is_same_v<T, int32_t>) {
                        (void)proxy.SetInt(name, v);
                    } else if constexpr (std::is_same_v<T, uint32_t>) {
                        (void)proxy.SetInt(name, static_cast<int32_t>(v));
                    } else if constexpr (std::is_same_v<T, bool>) {
                        (void)proxy.SetInt(name, v ? 1 : 0);
                    } else if constexpr (std::is_same_v<T, Matrix4>) {
                        (void)proxy.SetMatrix(name, v);
                    }
                },
                ov.value);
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
          capabilities(std::move(capabilitiesIn))
    {
        if (!shaders.sources) {
            shaders.sources = std::make_shared<ShaderFileSystem>();
        }
        if (!loader) {
            loader = [](const Uuid &id) { return AssetManager::Get()->LoadAsset(id); };
        }
        if (compilation == SceneMaterialCompilation::Asynchronous) {
            compilerPool = std::make_unique<ThreadPool>(1);
        }
    }

    AssetResourceFeeder::Impl::~Impl()
    {
        programs.clear();
        if (compilerPool) {
            compilerPool->WaitIdle();
        }
        watches.clear();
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
               watchedSerial.load(std::memory_order_acquire) + AssetManager::Get()->GetProductChangeSerial() + CurrentRigSerial();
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
            return found->second;
        }
        auto result = loader ? loader(id) : AssetPtr{};
        if (result) {
            assets.emplace(id, result);
            if (!watches.contains(id)) {
                watches.emplace(id, std::make_unique<AssetWatch>(id, *this));
            }
        }
        return result;
    }

    void AssetResourceFeeder::Impl::PruneObsoleteDeviceEpochLocked(uint64_t activeDeviceEpoch)
    {
        if (activeDeviceEpoch == 0u || activeDeviceEpoch == lastDeviceEpoch) {
            return;
        }
        if (lastDeviceEpoch != 0u) {
            std::erase_if(meshProxies, [&](const auto &item) { return std::get<2>(item.first) != activeDeviceEpoch; });
            std::erase_if(textureProxies, [&](const auto &item) { return std::get<2>(item.first) != activeDeviceEpoch; });
            std::erase_if(materialProxies, [&](const auto &item) { return std::get<2>(item.first) != activeDeviceEpoch; });
            std::erase_if(materialInstanceProxies, [&](const auto &item) { return std::get<2>(item.first) != activeDeviceEpoch; });
            std::erase_if(compiledMaterials, [&](const auto &item) { return std::get<2>(item.first) != activeDeviceEpoch; });
            std::erase_if(sceneMeshCache, [&](const auto &item) { return std::get<3>(item.first) != activeDeviceEpoch; });
            std::erase_if(skeletalCache, [&](const auto &item) { return std::get<5>(item.first) != activeDeviceEpoch; });
        }
        lastDeviceEpoch = activeDeviceEpoch;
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
            }
        }
        for (auto &[key, entry] : textureProxies) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
            }
        }
        for (auto &[key, entry] : materialProxies) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
            }
        }
        for (auto &[key, entry] : materialInstanceProxies) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
            }
        }
        for (auto &[key, entry] : compiledMaterials) {
            if (affected.contains(std::get<0>(key))) {
                entry.dirty = true;
            }
        }

        std::erase_if(sceneMeshCache, [&](const auto &item) {
            const auto &meshId = std::get<0>(item.first);
            const auto &matId  = std::get<1>(item.first);
            if (affected.contains(meshId) || affected.contains(matId)) {
                return true;
            }
            if (item.second) {
                for (const auto &part : item.second->parts) {
                    if (affected.contains(part.material.resource.product)) {
                        return true;
                    }
                }
            }
            return false;
        });

        std::unordered_set<Uuid> affectedGeometry;
        std::erase_if(skeletalCache, [&](const auto &item) {
            const auto &meshId = std::get<0>(item.first);
            const auto &matId  = std::get<1>(item.first);
            const auto &skinId = std::get<2>(item.first);
            const auto &rigId  = std::get<3>(item.first);
            bool        hit    = affected.contains(meshId) || affected.contains(matId) || affected.contains(skinId) || affected.contains(rigId);
            if (!hit && item.second && item.second->geometry) {
                for (const auto &part : item.second->geometry->parts) {
                    if (affected.contains(part.material.resource.product)) {
                        hit = true;
                        break;
                    }
                }
            }
            if (hit) {
                affectedGeometry.insert(meshId);
                affectedGeometry.insert(skinId);
                affectedGeometry.insert(rigId);
            }
            return hit;
        });

        for (const auto &id : affectedGeometry) {
            for (auto &[key, entry] : meshProxies) {
                if (std::get<0>(key) == id) {
                    entry.dirty = true;
                }
            }
            assets.erase(id);
            bounds.erase(id);
        }

        bool invalidatePrograms = false;
        for (const auto &rootId : roots) {
            const bool isKnownMeshOrTex =
                std::ranges::any_of(meshProxies, [&](const auto &item) { return std::get<0>(item.first) == rootId; }) ||
                std::ranges::any_of(textureProxies, [&](const auto &item) { return std::get<0>(item.first) == rootId; });
            const bool isKnownMaterial =
                std::ranges::any_of(materialProxies, [&](const auto &item) { return std::get<0>(item.first) == rootId; }) ||
                std::ranges::any_of(materialInstanceProxies, [&](const auto &item) { return std::get<0>(item.first) == rootId; }) ||
                std::ranges::any_of(compiledMaterials, [&](const auto &item) { return std::get<0>(item.first) == rootId; });
            if (isKnownMaterial || !isKnownMeshOrTex) {
                invalidatePrograms = true;
                break;
            }
        }
        if (invalidatePrograms) {
            programs.clear();
        }

        for (const auto &id : affected) {
            assets.erase(id);
            bounds.erase(id);
        }
        skinBindings.PruneExpired();
    }

    void AssetResourceFeeder::Impl::ReloadDirtyCachesLocked()
    {
        if (!host || host->IsClosed()) {
            return;
        }
        // Reload in dependency order: textures -> meshes -> materials -> material instances -> compiled variants.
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

        std::vector<MaterialCacheKey> dirtyMaterials;
        for (const auto &[key, entry] : materialProxies) {
            if (entry.dirty && !entry.compiledVariant.has_value()) {
                dirtyMaterials.push_back(key);
            }
        }
        for (const auto &key : dirtyMaterials) {
            const auto it = materialProxies.find(key);
            if (it != materialProxies.end() && it->second.dirty && !it->second.compiledVariant.has_value()) {
                (void)AcquireMaterialLocked(std::get<0>(key), it->second.info);
            }
        }

        std::vector<MaterialCacheKey> dirtyInstances;
        for (const auto &[key, entry] : materialInstanceProxies) {
            if (entry.dirty && !entry.compiledVariant.has_value()) {
                dirtyInstances.push_back(key);
            }
        }
        for (const auto &key : dirtyInstances) {
            const auto it = materialInstanceProxies.find(key);
            if (it != materialInstanceProxies.end() && it->second.dirty && !it->second.compiledVariant.has_value()) {
                (void)AcquireMaterialInstanceLocked(std::get<0>(key), it->second.info);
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
        const auto *rigSource  = Interface<ISkeletalRigSource>::Get()->GetApi();
        const auto  rigSerial  = rigSource ? rigSource->GetChangeSerial() : 0u;
        const bool  rigChanged = rigSource != lastRigSource || rigSerial != lastRigSerial;
        if (rigChanged) {
            skeletalCache.clear();
            skinBindings.PruneExpired();
            lastRigSource = rigSource;
            if (rigSerial == lastRigSerial) {
                sourceRevision.fetch_add(1u, std::memory_order_release);
            }
            lastRigSerial = rigSerial;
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
            if (AssetManager::Get()->ConsumeProductChanges(lastProductSerial, productChanged)) {
                dirtyRoots.insert(productChanged.begin(), productChanged.end());
                ApplyTargetedInvalidationsLocked(dirtyRoots);
            } else {
                // Ring buffer overflow fallback: mark cached proxies dirty in place without dropping logical handles.
                for (auto &[k, e] : meshProxies) {
                    e.dirty = true;
                }
                for (auto &[k, e] : textureProxies) {
                    e.dirty = true;
                }
                for (auto &[k, e] : materialProxies) {
                    e.dirty = true;
                }
                for (auto &[k, e] : materialInstanceProxies) {
                    e.dirty = true;
                }
                for (auto &[k, e] : compiledMaterials) {
                    e.dirty = true;
                }
                sceneMeshCache.clear();
                skeletalCache.clear();
                programs.clear();
                assets.clear();
                bounds.clear();
                skinBindings.PruneExpired();
                lastProductSerial = AssetManager::Get()->GetProductChangeSerial();
            }
            lastManualSerial  = curManual;
            lastWatchedSerial = curWatched;
        }

        ReloadDirtyCachesLocked();
    }

    void AssetResourceFeeder::Impl::Refresh()
    {
        std::lock_guard<std::mutex> lock(mutex);
        RefreshLocked();
    }

    std::variant<std::monostate, RendererError, AssetResourceFeeder::Impl::CachedMeshEntry *>
    AssetResourceFeeder::Impl::AcquireMeshLocked(const Uuid &id, const RendererInfo &info, bool checkSkinMode, bool expectedSkeletal)
    {
        if (!id || info.deviceEpoch == 0u) {
            return detail::InvalidSceneAsset("Scene mesh requires an explicit asset and live device epoch");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }
        const MeshCacheKey key{id, info.backend, info.deviceEpoch};
        auto               existingIt = meshProxies.find(key);
        if (existingIt != meshProxies.end() && !existingIt->second.dirty) {
            if (const auto assetIt = assets.find(id);
                assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                assetIt->second->GetType() == AssetTraits<Mesh>::ASSET_TYPE) {
                const auto   meshAsset = std::static_pointer_cast<Asset<Mesh>>(assetIt->second);
                const size_t subCount  = std::max<size_t>(1u, meshAsset->Data().subMeshes.size());
                if (assetIt->second->GetRevision() != existingIt->second.assetRevision || subCount != existingIt->second.subMeshCount) {
                    existingIt->second.dirty = true;
                }
            }
            if (!existingIt->second.dirty) {
                if (checkSkinMode && existingIt->second.hasSkinInputs != expectedSkeletal) {
                    return RendererError{RendererErrorCode::UNSUPPORTED, "Mesh influence layout does not match the component pose mode"};
                }
                return &existingIt->second;
            }
        }

        auto asset = LoadAssetLocked(id);
        if (!asset) {
            return detail::InvalidSceneAsset("Scene mesh asset could not be loaded");
        }
        if (!(asset->GetType() == AssetTraits<Mesh>::ASSET_TYPE)) {
            return detail::InvalidSceneAsset("Scene mesh asset type mismatch");
        }
        if (asset->GetStatus() == AssetBase::Status::FAILED) {
            return detail::InvalidSceneAsset("Scene mesh asset load failed");
        }
        if (!asset->IsLoaded()) {
            return std::monostate{};
        }
        const auto meshAsset = std::static_pointer_cast<Asset<Mesh>>(asset);
        if (checkSkinMode && meshAsset->Data().HasSkinInputs() != expectedSkeletal) {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Mesh influence layout does not match the component pose mode"};
        }

        std::vector<float> lodDistances;
        auto               converted = ConvertSceneMeshGeometry(*meshAsset, info, &lodDistances);
        if (const auto *error = std::get_if<RendererError>(&converted)) {
            return *error;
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
        bounds[id]                 = assetBounds;

        if (existingIt != meshProxies.end()) {
            auto          &entry   = existingIt->second;
            const uint64_t nextRev = (assetRev > entry.revision) ? assetRev : (entry.revision + 1u);
            const auto     hr      = host->HotReloadMesh(entry.proxy, std::move(geom), nextRev, std::move(lodDistances), std::move(cpuLoader));
            if (const auto *err = std::get_if<FrameError>(&hr)) {
                return RendererError{RendererErrorCode::INTERNAL_ERROR, err->message};
            }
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
            trackedRevisions[id]       = rawAssetRev;
            return &entry;
        }

        auto proxy = host->CreateMeshWithMetadata(std::move(geom), id, assetRev, 1u, info.deviceEpoch, std::move(lodDistances), std::move(cpuLoader));
        if (!proxy.IsValid()) {
            return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderMesh proxy"};
        }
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
        auto [it, inserted]        = meshProxies.emplace(key, std::move(entry));
        return &it->second;
    }

    std::variant<std::monostate, RendererError, AssetResourceFeeder::Impl::CachedTextureEntry *>
    AssetResourceFeeder::Impl::AcquireTextureLocked(const Uuid &id, const RendererInfo &info, SceneImageUsage usage)
    {
        if (!id || info.deviceEpoch == 0u) {
            return detail::InvalidSceneAsset("Scene image requires an explicit asset and live device epoch");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }
        const TextureCacheKey key{id, info.backend, info.deviceEpoch, usage};
        auto                  existingIt = textureProxies.find(key);
        if (existingIt != textureProxies.end() && !existingIt->second.dirty) {
            if (const auto assetIt = assets.find(id); assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                                                      assetIt->second->GetRevision() != existingIt->second.assetRevision) {
                existingIt->second.dirty = true;
            } else {
                return &existingIt->second;
            }
        }

        const auto asset = LoadAssetLocked(id);
        if (!asset || !(asset->GetType() == AssetTraits<Texture>::ASSET_TYPE)) {
            return detail::InvalidSceneAsset("Scene image asset type mismatch or missing asset");
        }
        if (asset->GetStatus() == AssetBase::Status::FAILED) {
            return detail::InvalidSceneAsset("Scene image asset load failed");
        }
        if (!asset->IsLoaded()) {
            return std::monostate{};
        }

        const auto        texAsset = std::static_pointer_cast<Asset<Texture>>(asset);
        RenderImageLayout layout;
        auto              converted = ConvertSceneTextureData(*texAsset, info, usage, &layout);
        if (const auto *error = std::get_if<RendererError>(&converted)) {
            return *error;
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
                return RendererError{RendererErrorCode::INTERNAL_ERROR, err->message};
            }
            entry.revision       = nextRev;
            entry.assetRevision  = rawAssetRev;
            entry.info           = info;
            entry.usage          = usage;
            entry.layout         = layout;
            entry.dirty          = false;
            trackedRevisions[id] = rawAssetRev;
            return &entry;
        }

        auto proxy = host->CreateTextureWithMetadata(std::move(decoded), id, assetRev, usageVariant, info.deviceEpoch);
        if (!proxy.IsValid()) {
            return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderTexture proxy"};
        }
        CachedTextureEntry entry;
        entry.proxy          = std::move(proxy);
        entry.revision       = assetRev;
        entry.assetRevision  = rawAssetRev;
        entry.info           = info;
        entry.usage          = usage;
        entry.layout         = layout;
        entry.dirty          = false;
        trackedRevisions[id] = rawAssetRev;
        auto [it, inserted]  = textureProxies.emplace(key, std::move(entry));
        return &it->second;
    }

    std::variant<std::monostate, RendererError, AssetResourceFeeder::Impl::CachedMaterialEntry *>
    AssetResourceFeeder::Impl::AcquireMaterialLocked(const Uuid &id, const RendererInfo &info)
    {
        if (!id || info.deviceEpoch == 0u) {
            return detail::InvalidSceneAsset("Scene material requires an explicit asset and live device epoch");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }
        const MaterialCacheKey key{id, info.backend, info.deviceEpoch};
        auto                   existingIt = materialProxies.find(key);
        if (existingIt != materialProxies.end() && !existingIt->second.dirty) {
            if (const auto assetIt = assets.find(id); assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                                                      assetIt->second->GetRevision() != existingIt->second.assetRevision) {
                existingIt->second.dirty = true;
            } else {
                return &existingIt->second;
            }
        }

        const auto asset = LoadAssetLocked(id);
        if (!asset || asset->GetStatus() == AssetBase::Status::FAILED) {
            return detail::InvalidSceneAsset("Scene material asset is missing or failed");
        }
        if (!asset->IsLoaded()) {
            return std::monostate{};
        }
        if (asset->GetUuid() != id || !(asset->GetType() == AssetTraits<Material>::ASSET_TYPE)) {
            return detail::InvalidSceneAsset("Scene material asset type or identity mismatch");
        }
        const auto &data = std::static_pointer_cast<Asset<Material>>(asset)->Data();
        std::string validation;
        if (!ValidateMaterialAssetData(data, validation)) {
            return detail::InvalidSceneAsset(std::move(validation));
        }

        std::unordered_set<Uuid> texDeps;
        for (const auto &prop : data.properties) {
            if (IsTextureProperty(prop.type)) {
                if (const auto *texId = std::get_if<Uuid>(&prop.value); texId && *texId) {
                    texDeps.insert(*texId);
                }
            }
        }
        if (!texDeps.empty()) {
            materialTextureDeps[id] = std::move(texDeps);
        } else {
            materialTextureDeps.erase(id);
        }

        const uint64_t rawAssetRev = asset->GetRevision();
        const uint64_t assetRev    = rawAssetRev ? rawAssetRev : 1u;

        if (existingIt != materialProxies.end()) {
            auto          &entry   = existingIt->second;
            const uint64_t nextRev = (assetRev > entry.revision) ? assetRev : (entry.revision + 1u);
            const auto     hr      = host->HotReloadMaterial(entry.proxy, {}, nextRev);
            if (const auto *err = std::get_if<FrameError>(&hr)) {
                return RendererError{RendererErrorCode::INTERNAL_ERROR, err->message};
            }
            entry.revision       = nextRev;
            entry.assetRevision  = rawAssetRev;
            entry.info           = info;
            entry.surface        = ResolveSurfaceFacts(id, data, nextRev);
            entry.dirty          = false;
            trackedRevisions[id] = rawAssetRev;
            return &entry;
        }

        auto proxy = host->CreateMaterialWithData({}, id, assetRev, 1u, info.deviceEpoch);
        if (!proxy.IsValid()) {
            return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderMaterial proxy"};
        }
        CachedMaterialEntry entry;
        entry.proxy          = std::move(proxy);
        entry.revision       = assetRev;
        entry.assetRevision  = rawAssetRev;
        entry.usageVariant   = 1u;
        entry.info           = info;
        entry.surface        = ResolveSurfaceFacts(id, data, assetRev);
        entry.dirty          = false;
        trackedRevisions[id] = rawAssetRev;
        auto [it, inserted]  = materialProxies.emplace(key, std::move(entry));
        return &it->second;
    }

    std::variant<std::monostate, RendererError, AssetResourceFeeder::Impl::CachedMaterialInstanceEntry *>
    AssetResourceFeeder::Impl::AcquireMaterialInstanceLocked(const Uuid &id, const RendererInfo &info)
    {
        if (!id || info.deviceEpoch == 0u) {
            return detail::InvalidSceneAsset("Scene material instance requires an explicit asset and live device epoch");
        }
        if (!host || host->IsClosed()) {
            return RendererError{RendererErrorCode::NOT_READY, "RenderResourceHost is unavailable or closed"};
        }
        const MaterialCacheKey key{id, info.backend, info.deviceEpoch};
        auto                   existingIt = materialInstanceProxies.find(key);
        if (existingIt != materialInstanceProxies.end() && !existingIt->second.dirty) {
            if (const auto assetIt = assets.find(id); assetIt != assets.end() && assetIt->second && assetIt->second->IsLoaded() &&
                                                      assetIt->second->GetRevision() != existingIt->second.assetRevision) {
                existingIt->second.dirty = true;
            } else {
                return &existingIt->second;
            }
        }

        const auto asset = LoadAssetLocked(id);
        if (!asset || asset->GetStatus() == AssetBase::Status::FAILED) {
            return detail::InvalidSceneAsset("Scene material instance asset is missing or failed");
        }
        if (!asset->IsLoaded()) {
            return std::monostate{};
        }
        if (asset->GetUuid() != id || !(asset->GetType() == AssetTraits<MaterialInstance>::ASSET_TYPE)) {
            return detail::InvalidSceneAsset("Scene material instance asset type or identity mismatch");
        }
        const auto &instance = std::static_pointer_cast<Asset<MaterialInstance>>(asset)->Data();
        if (instance.version != MaterialInstanceAssetData::CURRENT_VERSION || !instance.material) {
            return detail::InvalidSceneAsset("Scene material instance has an incompatible version or missing parent");
        }

        auto parentRes = AcquireMaterialLocked(instance.material, info);
        if (std::holds_alternative<std::monostate>(parentRes)) {
            return std::monostate{};
        }
        if (const auto *err = std::get_if<RendererError>(&parentRes)) {
            return *err;
        }
        CachedMaterialEntry &parentEntry = *std::get<CachedMaterialEntry *>(parentRes);
        const auto           parentAsset = LoadAssetLocked(instance.material);
        if (!parentAsset || !parentAsset->IsLoaded() || !(parentAsset->GetType() == AssetTraits<Material>::ASSET_TYPE)) {
            return detail::InvalidSceneAsset("Scene material instance parent is unavailable");
        }
        const auto &parentData = std::static_pointer_cast<Asset<Material>>(parentAsset)->Data();
        materialParents[id]    = instance.material;

        std::set<std::string> overrides;
        for (const auto &value : instance.valueOverrides) {
            const auto property = std::ranges::find(parentData.properties, value.name, &MaterialPropertyData::name);
            if (property == parentData.properties.end() || !overrides.insert(value.name).second || property->type != value.type ||
                !MaterialPropertyValueMatches(value.type, value.value) || IsTextureProperty(value.type)) {
                return detail::InvalidSceneAsset("Material instance value override has an unknown name or incompatible semantic type");
            }
            const auto typed = TypedProperty(MaterialPropertyData{value.name, value.type, value.value});
            if (const auto *err = std::get_if<RendererError>(&typed)) {
                return *err;
            }
        }

        std::vector<std::pair<Name, RenderTexture>> boundTextures;
        std::vector<RenderTexture>                  depTextures;
        std::unordered_set<Uuid>                    texDeps;
        for (const auto &texOv : instance.textureOverrides) {
            const auto property = std::ranges::find(parentData.properties, texOv.name, &MaterialPropertyData::name);
            if (property == parentData.properties.end() || !overrides.insert(texOv.name).second || !IsTextureProperty(property->type)) {
                return detail::InvalidSceneAsset("Material instance texture override has an unknown name or incompatible semantic type");
            }
            if (texOv.texture) {
                texDeps.insert(texOv.texture);
                auto texRes = AcquireTextureLocked(texOv.texture, info, SceneImageUsage::MATERIAL);
                if (std::holds_alternative<std::monostate>(texRes)) {
                    return std::monostate{};
                }
                if (const auto *err = std::get_if<RendererError>(&texRes)) {
                    return *err;
                }
                const auto &texEntry = *std::get<CachedTextureEntry *>(texRes);
                boundTextures.emplace_back(Name(texOv.name.c_str()), texEntry.proxy);
                depTextures.push_back(texEntry.proxy);
            }
        }
        if (!texDeps.empty()) {
            materialTextureDeps[id] = std::move(texDeps);
        } else {
            materialTextureDeps.erase(id);
        }

        const uint64_t rawAssetRev = asset->GetRevision();
        const uint64_t assetRev    = rawAssetRev ? rawAssetRev : 1u;

        if (existingIt != materialInstanceProxies.end()) {
            auto          &entry   = existingIt->second;
            const uint64_t nextRev = (assetRev > entry.revision) ? assetRev : (entry.revision + 1u);
            const auto     hr      = host->HotReloadMaterialInstance(entry.proxy, {}, nextRev);
            if (const auto *err = std::get_if<FrameError>(&hr)) {
                return RendererError{RendererErrorCode::INTERNAL_ERROR, err->message};
            }
            for (const auto &valOv : instance.valueOverrides) {
                ApplyScalarOverrideToProxy(entry.proxy, valOv);
            }
            for (const auto &[name, tex] : boundTextures) {
                (void)entry.proxy.SetTexture(name, tex);
            }
            entry.parentProxy        = parentEntry.proxy;
            entry.parentId           = instance.material;
            entry.revision           = nextRev;
            entry.assetRevision      = rawAssetRev;
            entry.info               = info;
            entry.dependencyTextures = std::move(depTextures);
            entry.dirty              = false;
            trackedRevisions[id]     = rawAssetRev;
            return &entry;
        }

        auto proxy = host->CreateMaterialInstanceWithData(parentEntry.proxy, {}, id, assetRev, 1u, info.deviceEpoch);
        if (!proxy.IsValid()) {
            return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to allocate RenderMaterialInstance proxy"};
        }
        for (const auto &valOv : instance.valueOverrides) {
            ApplyScalarOverrideToProxy(proxy, valOv);
        }
        for (const auto &[name, tex] : boundTextures) {
            (void)proxy.SetTexture(name, tex);
        }
        CachedMaterialInstanceEntry entry;
        entry.proxy              = std::move(proxy);
        entry.parentProxy        = parentEntry.proxy;
        entry.parentId           = instance.material;
        entry.revision           = assetRev;
        entry.assetRevision      = rawAssetRev;
        entry.usageVariant       = 1u;
        entry.info               = info;
        entry.dependencyTextures = std::move(depTextures);
        entry.dirty              = false;
        trackedRevisions[id]     = rawAssetRev;
        auto [it, inserted]      = materialInstanceProxies.emplace(key, std::move(entry));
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

    std::variant<RendererError, RenderMesh> AssetResourceFeeder::AcquireMesh(const Uuid &assetId, const RendererInfo &info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        auto res = impl->AcquireMeshLocked(assetId, info, false, false);
        if (std::holds_alternative<std::monostate>(res)) {
            return RendererError{RendererErrorCode::NOT_READY, "Scene mesh asset is still loading"};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        return std::get<Impl::CachedMeshEntry *>(res)->proxy;
    }

    std::variant<RendererError, RenderTexture>
    AssetResourceFeeder::AcquireTexture(const Uuid &assetId, const RendererInfo &info, SceneImageUsage usage)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        auto res = impl->AcquireTextureLocked(assetId, info, usage);
        if (std::holds_alternative<std::monostate>(res)) {
            return RendererError{RendererErrorCode::NOT_READY, "Scene texture asset is still loading"};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        return std::get<Impl::CachedTextureEntry *>(res)->proxy;
    }

    std::variant<RendererError, RenderMaterial> AssetResourceFeeder::AcquireMaterial(const Uuid &assetId, const RendererInfo &info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        auto res = impl->AcquireMaterialLocked(assetId, info);
        if (std::holds_alternative<std::monostate>(res)) {
            return RendererError{RendererErrorCode::NOT_READY, "Scene material asset is still loading"};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        return std::get<Impl::CachedMaterialEntry *>(res)->proxy;
    }

    std::variant<RendererError, RenderMaterialInstance> AssetResourceFeeder::AcquireMaterialInstance(const Uuid &assetId, const RendererInfo &info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        auto res = impl->AcquireMaterialInstanceLocked(assetId, info);
        if (std::holds_alternative<std::monostate>(res)) {
            return RendererError{RendererErrorCode::NOT_READY, "Scene material instance asset is still loading"};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        return std::get<Impl::CachedMaterialInstanceEntry *>(res)->proxy;
    }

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
        std::lock_guard<std::mutex> lock(impl->mutex);
        return impl->materialProxies.size();
    }

    size_t AssetResourceFeeder::GetCachedMaterialInstanceCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        return impl->materialInstanceProxies.size();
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
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        return impl->ResolveGeometryLocked(mesh, material, info, false, false);
    }

    SceneResourceResult AssetResourceFeeder::ResolveInstancedMesh(const Uuid &mesh, const Uuid &material, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        return impl->ResolveGeometryLocked(mesh, material, info, false, true);
    }

    SceneMeshGeometryResult AssetResourceFeeder::ResolveMeshGeometry(const Uuid &mesh, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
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
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        return impl->ResolveMaterialLocked(id, info, vertexMask, skeletal);
    }

    SceneSkeletalResult
    AssetResourceFeeder::ResolveSkeletal(const Uuid &mesh, const Uuid &material, const Uuid &skin, const Uuid &skeleton, RendererInfo info)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        return impl->ResolveSkeletalLocked(mesh, material, skin, skeleton, info);
    }

    SceneImageResult AssetResourceFeeder::ResolveImage(const Uuid &id, RendererInfo info, SceneImageUsage usage)
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->PruneObsoleteDeviceEpochLocked(info.deviceEpoch);
        impl->RefreshLocked();
        auto res = impl->AcquireTextureLocked(id, info, usage);
        if (std::holds_alternative<std::monostate>(res)) {
            return {};
        }
        if (const auto *err = std::get_if<RendererError>(&res)) {
            return *err;
        }
        const auto   &entry        = *std::get<Impl::CachedTextureEntry *>(res);
        const uint64_t usageVariant = usage == SceneImageUsage::ENVIRONMENT ? 2u : 3u;
        return std::make_shared<const SceneImageResources>(SceneImageResources{
            .resource = RenderResourceKey{id, entry.revision, usageVariant, info.deviceEpoch},
            .layout   = entry.layout,
            .texture  = entry.proxy,
        });
    }

} // namespace sky::aurora
