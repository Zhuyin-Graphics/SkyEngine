//
// Created on 2026/09/22.
//

#include <vegetation/VegetationSystem.h>

#include <algorithm>
#include <cmath>

namespace sky::vegetation {

    namespace {

        inline uint64_t MakeCellKey(int32_t cellX, int32_t cellY)
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(cellX)) << 32) |
                   static_cast<uint64_t>(static_cast<uint32_t>(cellY));
        }

        inline Vector3 CellCenter(float cellSize, int32_t cellX, int32_t cellY)
        {
            return Vector3(
                (static_cast<float>(cellX) + 0.5f) * cellSize,
                0.f,
                (static_cast<float>(cellY) + 0.5f) * cellSize);
        }

    } // namespace

    bool VegetationCellTask::DoWork()
    {
        bool ok           = false;
        cell.densityScale = densityScale;
        if (provider != nullptr) {
            cell.bounds = provider->GetCellBounds(cell.cellX, cell.cellY);
        }
        if (populator) {
            ok = populator(cell.cellX, cell.cellY, densityScale, cell);
        } else if (hasInstances) {
            cell.instances = instances;
            if (!cell.instances.empty()) {
                AABB b(cell.instances[0].position, cell.instances[0].position);
                for (const auto &inst : cell.instances) {
                    b.Merge(AABB(inst.position, inst.position));
                }
                cell.bounds = b;
            }
            ok = true;
        } else if (provider != nullptr && config != nullptr && palette != nullptr) {
            GenerateCellInstances(*provider, *config, *palette, cell.cellX, cell.cellY, densityScale, cell.instances);
            if (!cell.instances.empty()) {
                float minY = cell.instances[0].position.y;
                float maxY = minY;
                for (const auto &inst : cell.instances) {
                    minY = std::min(minY, inst.position.y);
                    maxY = std::max(maxY, inst.position.y);
                }
                cell.bounds.min.y = minY;
                cell.bounds.max.y = maxY;
            }
            ok = true;
        }
        succeeded.store(ok, std::memory_order_release);
        finished.store(true, std::memory_order_release);
        return ok;
    }

    VegetationSystem::VegetationSystem()
    {
        renderAdaptor.reset(VegetationRenderFactory::Get()->CreateAdaptor());
    }

    VegetationSystem::~VegetationSystem()
    {
        if (surfaceProvider != nullptr) {
            surfaceProvider->RemoveSurfaceListener(this);
        }
        CancelPending();
        if (renderAdaptor) {
            renderAdaptor->OnWorldDetached();
        }
    }

    void VegetationSystem::SetWindConfig(const VegetationWindConfig &inWind)
    {
        windConfig        = inWind;
        renderConfigDirty = true;
    }

    void VegetationSystem::SetRenderConfig(const VegetationRenderConfig &inConfig)
    {
        renderConfig      = inConfig;
        renderConfigDirty = true;
    }

    void VegetationSystem::SetInteractors(std::vector<VegetationInteractor> inInteractors)
    {
        if (inInteractors.size() > kMaxVegetationInteractors) {
            inInteractors.resize(kMaxVegetationInteractors);
        }
        interactors      = std::move(inInteractors);
        interactorsDirty = true;
    }

    void VegetationSystem::EnsureRenderAdaptor()
    {
        if (renderAdaptor) {
            return;
        }
        renderAdaptor.reset(VegetationRenderFactory::Get()->CreateAdaptor());
        if (!renderAdaptor) {
            return;
        }
        if (attachedWorld != nullptr) {
            renderAdaptor->OnWorldAttached(attachedWorld->GetRuntimeId());
        }
        renderAdaptor->OnRenderConfigChanged(windConfig, renderConfig);
        renderAdaptor->OnInteractorsUpdated(interactors);
        renderConfigDirty = false;
        interactorsDirty  = false;
        for (const auto &[key, cell] : loadedCells) {
            renderAdaptor->OnCellLoaded(VegetationRenderCell{cell.cellX, cell.cellY, cell.instances, cell.bounds, cell.densityScale});
        }
    }

    void VegetationSystem::SyncRenderState()
    {
        EnsureRenderAdaptor();
        if (!renderAdaptor) {
            return;
        }
        if (renderConfigDirty) {
            renderAdaptor->OnRenderConfigChanged(windConfig, renderConfig);
            renderConfigDirty = false;
        }
        if (interactorsDirty) {
            renderAdaptor->OnInteractorsUpdated(interactors);
            interactorsDirty = false;
        }
    }

    void VegetationSystem::SetSurfaceProvider(IVegetationSurfaceProvider *provider)
    {
        if (surfaceProvider != provider) {
            if (surfaceProvider != nullptr) {
                surfaceProvider->RemoveSurfaceListener(this);
            }
            surfaceProvider = provider;
            if (surfaceProvider != nullptr) {
                surfaceProvider->AddSurfaceListener(this);
            }
        }
        CancelPending();
        UnloadAllCells();
        failedCells.clear();
        ++surfaceGeneration;
        RebuildInstancesByCell();
    }

    void VegetationSystem::SetPalette(const VegetationPalette &inPalette)
    {
        palette    = inPalette;
        hasPalette = true;
        CancelPending();
        UnloadAllCells();
        failedCells.clear();
        ++surfaceGeneration;
    }

    void VegetationSystem::SetPlacementConfig(const VegetationPlacementConfig &inConfig)
    {
        config = inConfig;
        CancelPending();
        UnloadAllCells();
        failedCells.clear();
        ++surfaceGeneration;
    }

    void VegetationSystem::SetInstances(const std::vector<VegetationInstance> &inInstances)
    {
        instances = inInstances;
        CancelPending();
        UnloadAllCells();
        failedCells.clear();
        ++surfaceGeneration;
        RebuildInstancesByCell();
    }

    void VegetationSystem::RebuildInstancesByCell()
    {
        instancesByCell.clear();
        if (surfaceProvider == nullptr) {
            return;
        }

        const float cellSize = surfaceProvider->GetCellSize();
        if (cellSize <= 0.f) {
            return;
        }

        for (const auto &instance : instances) {
            const int32_t cellX = static_cast<int32_t>(std::floor(instance.position.x / cellSize));
            const int32_t cellY = static_cast<int32_t>(std::floor(instance.position.z / cellSize));
            instancesByCell[MakeCellKey(cellX, cellY)].push_back(instance);
        }
    }

    void VegetationSystem::OnVegetationSurfaceChanged(const AABB &region)
    {
        NotifyRegionChanged(region);
    }

    void VegetationSystem::CancelPending()
    {
        for (auto &entry : pendingCells) {
            entry.second->ResetTask();
        }
        pendingCells.clear();
    }

    void VegetationSystem::UnloadAllCells()
    {
        if (renderAdaptor) {
            for (const auto &[key, cell] : loadedCells) {
                (void)key;
                renderAdaptor->OnCellUnloaded(cell.cellX, cell.cellY);
            }
        }
        loadedCells.clear();
    }

    void VegetationSystem::OnAttachToWorld(World &world)
    {
        attachedWorld = &world;
        EnsureRenderAdaptor();
        if (renderAdaptor) {
            renderAdaptor->OnWorldAttached(world.GetRuntimeId());
            renderAdaptor->OnRenderConfigChanged(windConfig, renderConfig);
            renderAdaptor->OnInteractorsUpdated(interactors);
            renderConfigDirty = false;
            interactorsDirty  = false;
        }
    }

    void VegetationSystem::OnDetachFromWorld(World &world)
    {
        (void)world;
        CancelPending();
        loadedCells.clear();
        failedCells.clear();
        ++surfaceGeneration;
        if (renderAdaptor) {
            renderAdaptor->OnWorldDetached();
        }
        attachedWorld = nullptr;
    }

    bool VegetationSystem::SampleSurface(const Vector3 &worldPos, VegetationSurfaceSample &out) const
    {
        if (surfaceProvider == nullptr) {
            out = VegetationSurfaceSample{};
            return false;
        }
        return surfaceProvider->SampleSurface(worldPos, out);
    }

    bool VegetationSystem::IsCellLoaded(int32_t cellX, int32_t cellY) const
    {
        return loadedCells.count(MakeCellKey(cellX, cellY)) != 0;
    }

    bool VegetationSystem::IsCellFailed(int32_t cellX, int32_t cellY) const
    {
        return failedCells.count(MakeCellKey(cellX, cellY)) != 0;
    }

    float VegetationSystem::DensityScaleAt(float distanceSq) const
    {
        const float near = loadRadius * 0.5f;
        const float d    = std::sqrt(std::max(distanceSq, 0.f));
        if (d <= near) {
            return 1.f;
        }
        const float span = std::max(loadRadius - near, 1e-3f);
        const float t    = std::min((d - near) / span, 1.f);
        return 1.f - t * 0.9f;
    }

    void VegetationSystem::NotifyRegionChanged(const AABB &region)
    {
        if (surfaceProvider == nullptr) {
            return;
        }

        int32_t minX = 0;
        int32_t minY = 0;
        int32_t maxX = 0;
        int32_t maxY = 0;
        surfaceProvider->GetCellRange(region, minX, minY, maxX, maxY);

        for (int32_t y = minY; y <= maxY; ++y) {
            for (int32_t x = minX; x <= maxX; ++x) {
                const uint64_t key = MakeCellKey(x, y);
                if (loadedCells.erase(key) > 0 && renderAdaptor) {
                    renderAdaptor->OnCellUnloaded(x, y);
                }
                const auto iter = pendingCells.find(key);
                if (iter != pendingCells.end()) {
                    iter->second->ResetTask();
                    pendingCells.erase(iter);
                }
                failedCells.erase(key);
            }
        }
    }

    void VegetationSystem::Update()
    {
        SyncRenderState();
        if (!streamingEnabled || surfaceProvider == nullptr || !hasPalette) {
            return;
        }

        const float cellSize = surfaceProvider->GetCellSize();
        if (cellSize <= 0.f) {
            return;
        }

        const float unloadSq = unloadRadius * unloadRadius;
        const float loadSq   = loadRadius * loadRadius;

        // Unload cells beyond the unload radius.
        for (auto iter = loadedCells.begin(); iter != loadedCells.end();) {
            const auto &cell = iter->second;
            const Vector3 center = CellCenter(cellSize, cell.cellX, cell.cellY);
            const float dx = center.x - focus.x;
            const float dz = center.z - focus.z;
            if (dx * dx + dz * dz > unloadSq) {
                if (renderAdaptor) {
                    renderAdaptor->OnCellUnloaded(cell.cellX, cell.cellY);
                }
                iter = loadedCells.erase(iter);
            } else {
                ++iter;
            }
        }

        for (auto iter = pendingCells.begin(); iter != pendingCells.end();) {
            const auto &task = iter->second;
            const Vector3 center = CellCenter(cellSize, task->GetCell().cellX, task->GetCell().cellY);
            const float dx = center.x - focus.x;
            const float dz = center.z - focus.z;
            if (dx * dx + dz * dz > unloadSq) {
                task->ResetTask();
                iter = pendingCells.erase(iter);
            } else {
                ++iter;
            }
        }

        const int32_t focusX = static_cast<int32_t>(std::floor(focus.x / cellSize));
        const int32_t focusY = static_cast<int32_t>(std::floor(focus.z / cellSize));
        const int32_t radius = static_cast<int32_t>(std::ceil(loadRadius / cellSize));

        // Start prefetch for cells within the load radius.
        for (int32_t y = focusY - radius; y <= focusY + radius; ++y) {
            for (int32_t x = focusX - radius; x <= focusX + radius; ++x) {
                const uint64_t key = MakeCellKey(x, y);
                if (loadedCells.count(key) != 0 || pendingCells.count(key) != 0 || failedCells.count(key) != 0) {
                    continue;
                }

                const Vector3 center = CellCenter(cellSize, x, y);
                const float dx = center.x - focus.x;
                const float dz = center.z - focus.z;
                const float distanceSq = dx * dx + dz * dz;
                if (distanceSq > loadSq) {
                    continue;
                }

                auto       task        = CounterPtr<VegetationCellTask>(new VegetationCellTask());
                const auto instancesIt = instancesByCell.find(key);
                const std::vector<VegetationInstance> *cellInstances =
                    instancesIt != instancesByCell.end() ? &instancesIt->second : nullptr;
                task->Setup(surfaceProvider, &config, &palette, x, y, DensityScaleAt(distanceSq), cellInstances, cellPopulator, surfaceGeneration);
                pendingCells.emplace(key, task);
                if (taskSubmitter) {
                    taskSubmitter(task);
                } else {
                    task->StartAsync();
                }
            }
        }

        // Apply finished cells within the per-tick budget.
        uint32_t applied = 0;
        for (auto iter = pendingCells.begin(); iter != pendingCells.end() && applied < loadBudget;) {
            if (!iter->second->IsFinished()) {
                ++iter;
                continue;
            }

            if (iter->second->GetGeneration() != surfaceGeneration) {
                iter = pendingCells.erase(iter);
                continue;
            }

            if (iter->second->Succeeded()) {
                const VegetationCell cell = iter->second->GetCell();
                loadedCells.emplace(iter->first, cell);
                if (renderAdaptor) {
                    renderAdaptor->OnCellLoaded(VegetationRenderCell{cell.cellX, cell.cellY, cell.instances, cell.bounds, cell.densityScale});
                }
                ++applied;
            } else {
                failedCells.insert(iter->first);
            }
            iter = pendingCells.erase(iter);
        }
    }

} // namespace sky::vegetation
