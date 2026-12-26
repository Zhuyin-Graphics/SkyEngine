//
// Created on 2026/09/22.
//

#include <terrain/TerrainSystem.h>
#include <terrain/TerrainAddress.h>

#include <framework/interface/Interface.h>
#include <navigation/INavigationSystem.h>
#include <navigation/terrain/TerrainNavigationBridge.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sky::terrain {

    TerrainSystem::TerrainSystem()  = default;
    TerrainSystem::~TerrainSystem() = default;

    bool TerrainTileLoadTask::DoWork()
    {
        bool ok = false;
        if (sourceAsset != nullptr) {
            ok = bulkReader ? bulkReader(sourceAsset, bulkDesc, lod, copy)
                            : ReadTerrainTileLodFromBulk(*sourceAsset, bulkDesc, lod, copy);
        } else if (source != nullptr) {
            const TerrainLodPayload *payload = source->GetLod(lod);
            if (payload != nullptr) {
                copy = *payload;
                ok   = true;
            }
        }
        succeeded.store(ok, std::memory_order_release);
        finished.store(true, std::memory_order_release);
        return ok;
    }

    void TerrainSystem::SubmitTask(const CounterPtr<Task> &task)
    {
        if (taskSubmitter) {
            taskSubmitter(task);
        } else {
            task->StartAsync();
        }
    }

    bool TerrainSystem::Setup(const TerrainAssetData &data)
    {
        for (auto &entry : pendingLoads) {
            entry.second->ResetTask();
        }
        for (auto &entry : pendingGenerates) {
            entry.second->ResetTask();
        }
        field.Clear();
        loadedTiles.clear();
        loadedLodData.clear();
        pendingLoads.clear();
        failedLoads.clear();
        ++assetGeneration;
        sourceAsset.reset();
        availableTiles.clear();
        availableBulkTiles.clear();
        generatedTiles.clear();
        pendingGenerates.clear();
        renderPendingAdded.clear();
        renderPendingRemoved.clear();
        renderResetPending = true;
        renderConfigDirty  = true;

        field.SetMeta(data.meta);
        manifest = data.manifest;

        for (const auto &tile : data.tiles) {
            availableTiles.emplace(tile.coord, &tile);
        }

        // Hole / no-data tiles are never loaded (no surface data).
        holeTiles.clear();
        for (const auto &info : manifest) {
            if (!info.hasData) {
                holeTiles.insert(info.coord);
                availableTiles.erase(info.coord);
            }
        }

        hasData = true;
        return true;
    }

    bool TerrainSystem::Setup(const TerrainAssetPtr &asset)
    {
        if (!asset) {
            return false;
        }
        const TerrainAssetData &data = asset->Data();
        Setup(data);
        sourceAsset = asset;
        for (const auto &tileSlice : data.tileSlices) {
            if (holeTiles.count(tileSlice.coord) == 0) {
                availableBulkTiles[tileSlice.coord] = tileSlice;
            }
        }
        return true;
    }

    void TerrainSystem::OnTerrainChanged()
    {
        for (auto &entry : pendingLoads) {
            entry.second->ResetTask();
        }
        for (auto &entry : pendingGenerates) {
            entry.second->ResetTask();
        }
        pendingLoads.clear();
        pendingGenerates.clear();
        failedLoads.clear();
        ++assetGeneration;
        for (const auto &key : loadedTiles) {
            pendingRemoved.push_back(TerrainTileLodRef{key.coord, key.lod});
            renderPendingRemoved.push_back(TerrainTileLodRef{key.coord, key.lod});
        }
        loadedTiles.clear();
        loadedLodData.clear();
        generatedTiles.clear();
        field.Clear();
        renderPendingAdded.clear();
        renderResetPending = true;
    }

    uint32_t TerrainSystem::GetLoadedLodCount(uint32_t lod) const
    {
        uint32_t count = 0;
        for (const auto &key : loadedTiles) {
            if (key.lod == lod) {
                ++count;
            }
        }
        return count;
    }

    bool TerrainSystem::IsTileLoaded(const TerrainTileCoord &coord, uint32_t lod) const
    {
        return loadedTiles.find(TileLodKey{coord, lod}) != loadedTiles.end();
    }

    bool TerrainSystem::IsTileLoadFailed(const TerrainTileCoord &coord, uint32_t lod) const
    {
        return failedLoads.find(TileLodKey{coord, lod}) != failedLoads.end();
    }

    void TerrainSystem::UpdateStreaming()
    {
        if (!streamingEnabled || !hasData) {
            return;
        }
        if (availableTiles.empty() && availableBulkTiles.empty() && !generationEnabled) {
            return;
        }

        const TerrainMeta &meta      = field.GetMeta();
        const float        tileWorld = meta.GetTileWorldSize();
        if (tileWorld <= 0.f) {
            return;
        }

        const uint32_t lodCount = meta.lodCount > 0 ? meta.lodCount : 1u;
        const float    half     = tileWorld * 0.5f;

        auto distanceSq = [&](const TerrainTileCoord &coord) {
            const Vector3 origin = TileToWorld(meta, coord);
            const float   dx = origin.x + half - focus.x;
            const float   dz = origin.z + half - focus.z;
            return dx * dx + dz * dz;
        };

        // Unload entries that left their LOD's band (too far, or moved into a finer annulus).
        for (auto iter = loadedTiles.begin(); iter != loadedTiles.end();) {
            const uint32_t q    = iter->lod;
            const float    d2   = distanceSq(iter->coord);
            const float    outU = LodOuterUnload(q);
            const float    inL  = LodInnerLoad(q);

            if (d2 > outU * outU || d2 < inL * inL) {
                if (q == 0) {
                    field.RemoveTile(iter->coord);
                }
                loadedLodData.erase(*iter);
                pendingRemoved.push_back(TerrainTileLodRef{iter->coord, q});
                renderPendingRemoved.push_back(TerrainTileLodRef{iter->coord, q});
                iter = loadedTiles.erase(iter);
            } else {
                ++iter;
            }
        }

        const auto center = WorldToTile(meta, focus);

        // Generate missing tiles on demand (bounded to the outermost load radius).
        if (generationEnabled) {
            const auto radius = static_cast<int32_t>(std::ceil(LodOuterLoad(lodCount - 1) / tileWorld));
            for (int32_t y = center.y - radius; y <= center.y + radius; ++y) {
                for (int32_t x = center.x - radius; x <= center.x + radius; ++x) {
                    const TerrainTileCoord coord{x, y};
                    if (holeTiles.count(coord) != 0) {
                        continue;
                    }
                    if (availableTiles.count(coord) != 0 || availableBulkTiles.count(coord) != 0 ||
                        generatedTiles.count(coord) != 0 || pendingGenerates.count(coord) != 0) {
                        continue;
                    }

                    auto task = CounterPtr<TerrainTileGenerateTask>(new TerrainTileGenerateTask());
                    task->Setup(&generateConfig, &meta, coord, assetGeneration);
                    pendingGenerates.emplace(coord, task);
                    SubmitTask(task);
                }
            }
        }

        // Apply finished generated tiles so they become addressable for loading.
        uint32_t generated = 0;
        for (auto iter = pendingGenerates.begin(); iter != pendingGenerates.end() && generated < loadBudgetPerTick;) {
            if (!iter->second->IsFinished()) {
                ++iter;
                continue;
            }

            if (iter->second->GetGeneration() == assetGeneration && iter->second->Succeeded()) {
                TerrainTilePayload payload = iter->second->GetPayload();
                auto [ins, inserted]       = generatedTiles.emplace(iter->first, std::move(payload));
                if (inserted) {
                    availableTiles[iter->first] = &ins->second;
                }
                ++generated;
            }
            iter = pendingGenerates.erase(iter);
        }

        // Scan each LOD's annulus and start async prefetches.
        for (uint32_t q = 0; q < lodCount; ++q) {
            const float outer = LodOuterLoad(q);
            const float inner = LodInnerLoad(q);
            if (outer <= inner) {
                continue;
            }

            const auto radius = static_cast<int32_t>(std::ceil(outer / tileWorld));
            for (int32_t y = center.y - radius; y <= center.y + radius; ++y) {
                for (int32_t x = center.x - radius; x <= center.x + radius; ++x) {
                    const TerrainTileCoord coord{x, y};
                    const TileLodKey       key{coord, q};

                    if (loadedTiles.count(key) != 0 || pendingLoads.count(key) != 0 || failedLoads.count(key) != 0) {
                        continue;
                    }

                    const auto iter         = availableTiles.find(coord);
                    const bool hasMemoryLod = (iter != availableTiles.end() && iter->second->GetLodCount() > q);
                    const auto bulkIter     = hasMemoryLod ? availableBulkTiles.end() : availableBulkTiles.find(coord);
                    const bool hasBulkLod   = (!hasMemoryLod && sourceAsset != nullptr &&
                                               bulkIter != availableBulkTiles.end() && bulkIter->second.GetLodCount() > q);
                    if (!hasMemoryLod && !hasBulkLod) {
                        continue;
                    }

                    const float d2 = distanceSq(coord);
                    if (d2 >= outer * outer || d2 < inner * inner) {
                        continue;
                    }

                    auto task = CounterPtr<TerrainTileLoadTask>(new TerrainTileLoadTask());
                    if (hasMemoryLod) {
                        task->Setup(iter->second, q, assetGeneration);
                    } else {
                        task->SetupBulk(sourceAsset, bulkIter->second, q, tileLodReader, assetGeneration);
                    }
                    pendingLoads.emplace(key, task);
                    SubmitTask(task);
                }
            }
        }

        // Apply finished prefetches on the main thread within the per-tick budget; drop drifted pendings.
        uint32_t applied = 0;
        for (auto iter = pendingLoads.begin(); iter != pendingLoads.end() && applied < loadBudgetPerTick;) {
            const TileLodKey &key  = iter->first;
            const float       d2   = distanceSq(key.coord);
            const float       outU = LodOuterUnload(key.lod);
            const float       inL  = LodInnerLoad(key.lod);

            if (d2 > outU * outU || d2 < inL * inL) {
                iter->second->ResetTask();
                iter = pendingLoads.erase(iter);
                continue;
            }

            if (!iter->second->IsFinished()) {
                ++iter;
                continue;
            }

            if (iter->second->GetGeneration() != assetGeneration) {
                iter = pendingLoads.erase(iter);
                continue;
            }

            bool ok           = iter->second->Succeeded();
            bool addedToField = false;
            if (ok) {
                if (key.lod == 0) {
                    ok           = field.AddTile(key.coord, iter->second->GetCopy());
                    addedToField = ok;
                }
                if (ok) {
                    TerrainRenderTileLodData decoded;
                    if (DecodeTileLodData(key.coord, key.lod, iter->second->GetCopy(), decoded)) {
                        loadedLodData[key] = std::move(decoded);
                        renderPendingAdded.push_back(key);
                        loadedTiles.insert(key);
                        pendingAdded.push_back(TerrainTileLodRef{key.coord, key.lod});
                    } else {
                        if (addedToField) {
                            field.RemoveTile(key.coord);
                        }
                        ok = false;
                    }
                }
            }

            if (ok) {
                ++applied;
            } else {
                failedLoads.insert(key);
            }
            iter = pendingLoads.erase(iter);
        }
    }

    void TerrainSystem::Tick(float time)
    {
        UpdateStreaming();
        PublishRenderSnapshot();
        EnsureNavigationBridge();
        if (navBridge && navBridge->IsAttached()) {
            navBridge->GetRebuildCoordinator().Update();
        }
    }

    void TerrainSystem::SetMaterialConfig(const TerrainMaterialConfig &config)
    {
        materialConfig    = config;
        renderConfigDirty = true;
    }

    bool TerrainSystem::DecodeTileLodData(const TerrainTileCoord  &coord,
                                          uint32_t                 lod,
                                          const TerrainLodPayload &payload,
                                          TerrainRenderTileLodData &outData) const
    {
        const TerrainMeta &meta        = field.GetMeta();
        const uint32_t     vertSize    = meta.GetLodVertexSize(lod);
        const uint64_t     vertCount64 = static_cast<uint64_t>(vertSize) * vertSize;
        const uint32_t     sampleSize  = meta.GetHeightSampleSize();
        if (!IsValidTerrainHeightFormat(meta.heightFormat) || sampleSize == 0u || vertSize < 2u ||
            vertCount64 > std::numeric_limits<uint32_t>::max() ||
            vertCount64 > std::numeric_limits<size_t>::max() / sampleSize ||
            payload.height.size() < static_cast<size_t>(vertCount64) * sampleSize) {
            return false;
        }
        const uint32_t vertCount = static_cast<uint32_t>(vertCount64);

        outData            = {};
        outData.coord      = coord;
        outData.lod        = lod;
        outData.vertexSize = vertSize;
        outData.heights.resize(vertCount);

        float minH = std::numeric_limits<float>::max();
        float maxH = std::numeric_limits<float>::lowest();
        for (uint32_t i = 0; i < vertCount; ++i) {
            float h = 0.f;
            if (meta.heightFormat == TerrainHeightFormat::R16_UNORM) {
                uint16_t raw = 0u;
                std::memcpy(&raw, payload.height.data() + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
                h = (static_cast<float>(raw) / 65535.f) * meta.heightScale + meta.heightOffset;
            } else {
                float raw = 0.f;
                std::memcpy(&raw, payload.height.data() + static_cast<size_t>(i) * sizeof(float), sizeof(float));
                h = raw * meta.heightScale + meta.heightOffset;
            }
            outData.heights[i] = h;
            minH               = std::min(minH, h);
            maxH               = std::max(maxH, h);
        }
        outData.minHeight = minH;
        outData.maxHeight = maxH;

        const size_t expectedSplat = static_cast<size_t>(vertCount) * 4u;
        if (!payload.splat.empty() && payload.splat[0].size() >= expectedSplat) {
            outData.splatRgba.assign(payload.splat[0].begin(), payload.splat[0].begin() + static_cast<ptrdiff_t>(expectedSplat));
        }
        return true;
    }

    bool TerrainSystem::GetLoadedTileLodData(const TerrainTileCoord &coord, uint32_t lod, TerrainRenderTileLodData &outData) const
    {
        const auto iter = loadedLodData.find(TileLodKey{coord, lod});
        if (iter == loadedLodData.end()) {
            return false;
        }
        outData = iter->second;
        return true;
    }

    void TerrainSystem::PublishRenderSnapshot()
    {
        if (attachedWorld == nullptr || !hasData) {
            return;
        }
        auto *sink = Interface<ITerrainRenderSink>::Get()->GetApi();
        if (sink == nullptr) {
            lastSubmittedSink = nullptr;
            return;
        }

        const bool sinkChanged = (sink != lastSubmittedSink);
        if (!sinkChanged && !renderResetPending && !renderConfigDirty && renderPendingAdded.empty() && renderPendingRemoved.empty()) {
            return;
        }

        auto snapshot      = std::make_shared<TerrainRenderSnapshot>();
        snapshot->worldId  = attachedWorld->GetRuntimeId();
        snapshot->revision = ++renderRevision;
        snapshot->resetAll = sinkChanged || renderResetPending;
        snapshot->meta     = field.GetMeta();
        snapshot->material = materialConfig;

        if (snapshot->resetAll) {
            snapshot->addedOrUpdated.reserve(loadedLodData.size());
            for (const auto &[key, data] : loadedLodData) {
                snapshot->addedOrUpdated.push_back(data);
            }
        } else {
            snapshot->removed = renderPendingRemoved;
            std::unordered_set<TileLodKey, TileLodHash> uniqueAdded(renderPendingAdded.begin(), renderPendingAdded.end());
            snapshot->addedOrUpdated.reserve(uniqueAdded.size());
            for (const auto &key : uniqueAdded) {
                if (const auto iter = loadedLodData.find(key); iter != loadedLodData.end()) {
                    snapshot->addedOrUpdated.push_back(iter->second);
                }
            }
        }

        renderPendingAdded.clear();
        renderPendingRemoved.clear();
        renderResetPending = false;
        renderConfigDirty  = false;
        lastSubmittedSink  = sink;
        sink->Submit(std::move(snapshot));
    }

    bool TerrainSystem::SampleRegionLod0(const AABB &bounds, ITerrainRegionSink &sink) const
    {
        TerrainTileCoord minCoord;
        TerrainTileCoord maxCoord;
        TileRangeForBounds(field.GetMeta(), bounds, minCoord, maxCoord);

        bool complete = true;
        for (int32_t y = minCoord.y; y <= maxCoord.y; ++y) {
            for (int32_t x = minCoord.x; x <= maxCoord.x; ++x) {
                const TerrainTileCoord coord{x, y};
                const float          *heights = nullptr;
                uint32_t              size    = 0;
                if (field.GetTileHeights(coord, heights, size)) {
                    sink.OnTerrainTileLod0(coord, field.GetMeta(), heights, size);
                } else {
                    complete = false;
                }
            }
        }
        return complete;
    }

    bool TerrainSystem::ConsumeResidencyDelta(std::vector<TerrainTileLodRef> &added, std::vector<TerrainTileLodRef> &removed)
    {
        const bool changed = !pendingAdded.empty() || !pendingRemoved.empty();
        added.swap(pendingAdded);
        removed.swap(pendingRemoved);
        pendingAdded.clear();
        pendingRemoved.clear();
        return changed;
    }

    void TerrainSystem::AddChangeListener(ITerrainChangeListener *listener)
    {
        if (listener == nullptr) {
            return;
        }
        if (std::find(changeListeners.begin(), changeListeners.end(), listener) == changeListeners.end()) {
            changeListeners.push_back(listener);
        }
    }

    void TerrainSystem::RemoveChangeListener(ITerrainChangeListener *listener)
    {
        changeListeners.erase(std::remove(changeListeners.begin(), changeListeners.end(), listener), changeListeners.end());
    }

    void TerrainSystem::NotifyTilesChanged(const std::vector<TerrainTileCoord> &coords)
    {
        for (const auto &c : coords) {
            for (auto iter = loadedTiles.begin(); iter != loadedTiles.end();) {
                if (iter->coord == c) {
                    if (iter->lod == 0) {
                        field.RemoveTile(c);
                    }
                    loadedLodData.erase(*iter);
                    pendingRemoved.push_back(TerrainTileLodRef{iter->coord, iter->lod});
                    renderPendingRemoved.push_back(TerrainTileLodRef{iter->coord, iter->lod});
                    iter = loadedTiles.erase(iter);
                } else {
                    ++iter;
                }
            }

            for (auto iter = pendingLoads.begin(); iter != pendingLoads.end();) {
                if (iter->first.coord == c) {
                    iter->second->ResetTask();
                    iter = pendingLoads.erase(iter);
                } else {
                    ++iter;
                }
            }
            if (const auto genTask = pendingGenerates.find(c); genTask != pendingGenerates.end()) {
                genTask->second->ResetTask();
                pendingGenerates.erase(genTask);
            }
            for (auto iter = failedLoads.begin(); iter != failedLoads.end();) {
                if (iter->coord == c) {
                    iter = failedLoads.erase(iter);
                } else {
                    ++iter;
                }
            }

            const auto gen = generatedTiles.find(c);
            if (gen != generatedTiles.end()) {
                availableTiles.erase(c);
                generatedTiles.erase(gen);
            }
        }

        for (auto *listener : changeListeners) {
            listener->OnTerrainTilesChanged(coords);
        }
    }

    void TerrainSystem::EnsureNavigationBridge()
    {
        if (attachedWorld == nullptr) {
            return;
        }
        auto *navSys = static_cast<ai::INavigationSystem *>(attachedWorld->GetSubSystem(Name(ai::INavigationSystem::NAME.data())));
        if (navSys == nullptr) {
            if (navBridge) {
                navBridge->Shutdown(false);
                navBridge.reset();
            }
            return;
        }
        ai::NaviMeshBuildParams params;
        if (auto mesh = navSys->GetNaviMesh()) {
            params.agent                  = mesh->GetAgentConfig();
            params.resolution             = mesh->GetResolution();
            params.bounds                 = mesh->GetBounds();
            params.maxSimplificationError = mesh->GetMaxSimplificationError();
            params.maxTiles               = mesh->GetMaxTiles();
            params.tileVoxels             = ai::ComputeTileVoxels(params.resolution.tileSize, params.resolution.cellSize);
            if (params.tileVoxels > 0 && std::isfinite(params.resolution.cellSize) && params.resolution.cellSize > 0.f) {
                params.resolution.tileSize = static_cast<float>(params.tileVoxels) * params.resolution.cellSize;
            }
            params.borderSize             = static_cast<int32_t>(std::ceil(params.agent.radius / std::max(params.resolution.cellSize, 1e-4f))) + 3;
        }
        if (navBridge && navBridge->IsAttached()) {
            if (navBridge->GetNavigationSystem() == navSys) {
                navBridge->UpdateBuildParams(params);
                return;
            }
            navBridge->Shutdown(false);
        }
        if (!navBridge) {
            navBridge = std::make_unique<ai::TerrainNavigationBridge>();
        }
        navBridge->SetupBorrowed(attachedWorld, this, params);
    }

    void TerrainSystem::OnAttachToWorld(World &world)
    {
        attachedWorld = &world;
        EnsureNavigationBridge();
    }

    void TerrainSystem::OnDetachFromWorld(World &world)
    {
        if (navBridge) {
            auto *liveNav = static_cast<ai::INavigationSystem *>(world.GetSubSystem(Name(ai::INavigationSystem::NAME.data())));
            navBridge->Shutdown(liveNav != nullptr && liveNav == navBridge->GetNavigationSystem());
            navBridge.reset();
        }
        if (attachedWorld != nullptr) {
            if (auto *sink = Interface<ITerrainRenderSink>::Get()->GetApi(); sink != nullptr) {
                sink->RemoveWorld(attachedWorld->GetRuntimeId());
            }
        }
        lastSubmittedSink = nullptr;
        attachedWorld     = nullptr;
        for (auto &entry : pendingLoads) {
            entry.second->ResetTask();
        }
        for (auto &entry : pendingGenerates) {
            entry.second->ResetTask();
        }
        pendingLoads.clear();
        pendingGenerates.clear();
        failedLoads.clear();
        ++assetGeneration;
        loadedTiles.clear();
        loadedLodData.clear();
        renderPendingAdded.clear();
        renderPendingRemoved.clear();
        renderResetPending = false;
        renderConfigDirty  = false;
        generatedTiles.clear();
        availableTiles.clear();
        availableBulkTiles.clear();
        sourceAsset.reset();
        field.Clear();
        hasData = false;
    }

} // namespace sky::terrain
