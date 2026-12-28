//
// Created on 2026/09/22.
//

#pragma once

#include <framework/world/World.h>

#include <vegetation/VegetationPlacement.h>
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/VegetationSurface.h>
#include <vegetation/VegetationSystemInterface.h>
#include <vegetation/VegetationTypes.h>

#include <core/async/Task.h>

#include <atomic>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sky::vegetation {

    struct VegetationCell {
        int32_t                         cellX        = 0;
        int32_t                         cellY        = 0;
        std::vector<VegetationInstance> instances;
        AABB                            bounds;
        float                           densityScale = 1.f;
    };

    using TaskSubmitFn   = std::function<void(const CounterPtr<Task> &)>;
    using CellPopulateFn = std::function<bool(int32_t, int32_t, float, VegetationCell &)>;

    // Off-thread cell population (deterministic placement).
    class VegetationCellTask : public Task {
    public:
        void Setup(const IVegetationSurfaceProvider      *inProvider,
                   const VegetationPlacementConfig       *inConfig,
                   const VegetationPalette               *inPalette,
                   int32_t                                inCellX,
                   int32_t                                inCellY,
                   float                                  inDensityScale,
                   const std::vector<VegetationInstance> *inInstances  = nullptr,
                   CellPopulateFn                         inPopulator  = {},
                   uint64_t                               inGeneration = 0u)
        {
            provider     = inProvider;
            config       = inConfig;
            palette      = inPalette;
            densityScale = inDensityScale;
            populator    = std::move(inPopulator);
            generation   = inGeneration;
            instances.clear();
            hasInstances = false;
            cell         = {};
            cell.cellX   = inCellX;
            cell.cellY   = inCellY;
            if (inInstances != nullptr) {
                instances    = *inInstances;
                hasInstances = true;
            }
            succeeded.store(false, std::memory_order_relaxed);
            finished.store(false, std::memory_order_relaxed);
        }

        const VegetationCell &GetCell() const { return cell; }
        uint64_t              GetGeneration() const { return generation; }
        bool                  IsFinished() const { return finished.load(std::memory_order_acquire); }
        bool                  Succeeded() const { return succeeded.load(std::memory_order_acquire); }

    protected:
        bool DoWork() override;

    private:
        const IVegetationSurfaceProvider *provider     = nullptr;
        const VegetationPlacementConfig  *config       = nullptr;
        const VegetationPalette          *palette      = nullptr;
        float                             densityScale = 1.f;
        CellPopulateFn                    populator;
        uint64_t                          generation   = 0u;
        std::vector<VegetationInstance>   instances;
        bool                              hasInstances = false;
        VegetationCell                    cell;
        std::atomic_bool                  finished{false};
        std::atomic_bool                  succeeded{false};
    };

    // Per-world vegetation runtime: owns the palette/config and pages cells around a focus position.
    class VegetationSystem : public IWorldSubSystem, public IVegetationSurfaceListener, public IVegetationSystem {
    public:
        using TaskSubmitFn   = sky::vegetation::TaskSubmitFn;
        using CellPopulateFn = sky::vegetation::CellPopulateFn;

        VegetationSystem();
        ~VegetationSystem() override;

        static constexpr std::string_view NAME = "Vegetation";

        void SetSurfaceProvider(IVegetationSurfaceProvider *provider) override;
        const IVegetationSurfaceProvider *GetSurfaceProvider() const { return surfaceProvider; }
        bool HasSurface() const override { return surfaceProvider != nullptr; }

        // IVegetationSurfaceListener: invalidate cells overlapping a changed surface region.
        void OnVegetationSurfaceChanged(const AABB &region) override;

        void SetPalette(const VegetationPalette &inPalette) override;
        void SetPlacementConfig(const VegetationPlacementConfig &inConfig) override;

        // Asset-provided instances (e.g. imported foliage) override procedural placement for their cells.
        void SetInstances(const std::vector<VegetationInstance> &inInstances);

        // Optional execution and population hooks for deterministic scheduling and failure testing.
        void SetTaskSubmitter(TaskSubmitFn submitter) { taskSubmitter = std::move(submitter); }
        void SetCellPopulator(CellPopulateFn populator) { cellPopulator = std::move(populator); }

        void SetStreamingEnabled(bool enable) override { streamingEnabled = enable; }
        void SetStreamingFocus(const Vector3 &position) override { focus = position; }
        void SetStreamingRadii(float load, float unload) override
        {
            loadRadius   = load;
            unloadRadius = unload;
        }
        void SetLoadBudget(uint32_t budget) override { loadBudget = budget; }

        void SetWindConfig(const VegetationWindConfig &inWind);
        const VegetationWindConfig &GetWindConfig() const { return windConfig; }

        void SetRenderConfig(const VegetationRenderConfig &inConfig);
        const VegetationRenderConfig &GetRenderConfig() const { return renderConfig; }

        void SetInteractors(std::vector<VegetationInteractor> inInteractors);
        const std::vector<VegetationInteractor> &GetInteractors() const { return interactors; }

        // Synchronizes current world/config/interactor state with the active render adaptor (if registered).
        void SyncRenderState();

        // Returns false (and leaves out invalid) when no surface provider is registered.
        bool SampleSurface(const Vector3 &worldPos, VegetationSurfaceSample &out) const override;

        void Update();
        void Tick(float time) override { Update(); }

        uint32_t GetLoadedCellCount() const override { return static_cast<uint32_t>(loadedCells.size()); }
        uint32_t GetPendingCellCount() const { return static_cast<uint32_t>(pendingCells.size()); }
        uint32_t GetFailedCellCount() const { return static_cast<uint32_t>(failedCells.size()); }
        const std::unordered_map<uint64_t, VegetationCell> &GetLoadedCells() const { return loadedCells; }
        bool IsCellLoaded(int32_t cellX, int32_t cellY) const override;
        bool IsCellFailed(int32_t cellX, int32_t cellY) const;

        // Invalidates cells overlapping a changed surface region.
        void NotifyRegionChanged(const AABB &region) override;

    private:
        void OnAttachToWorld(World &world) override;
        void OnDetachFromWorld(World &world) override;

        bool  EnsureRenderAdaptor();
        void  CancelPending();
        void  UnloadAllCells();
        void  ResetCells();
        void  RebuildInstancesByCell();
        float DensityScaleAt(float distanceSq) const;

        World                                    *attachedWorld   = nullptr;
        IVegetationSurfaceProvider               *surfaceProvider = nullptr;
        std::shared_ptr<IVegetationRenderAdaptor> renderAdaptor;
        VegetationPalette                         palette;
        VegetationPlacementConfig                 config;
        bool                                      hasPalette = false;

        VegetationWindConfig              windConfig;
        VegetationRenderConfig            renderConfig;
        std::vector<VegetationInteractor> interactors;
        bool                              renderConfigDirty = true;
        bool                              interactorsDirty  = true;

        std::vector<VegetationInstance> instances;
        std::unordered_map<uint64_t, std::vector<VegetationInstance>> instancesByCell;

        bool     streamingEnabled = false;
        Vector3  focus;
        float    loadRadius   = 64.f;
        float    unloadRadius = 96.f;
        uint32_t loadBudget   = 8;

        std::unordered_map<uint64_t, VegetationCell>                  loadedCells;
        std::unordered_map<uint64_t, CounterPtr<VegetationCellTask>>  pendingCells;
        std::unordered_set<uint64_t>                                  failedCells;
        TaskSubmitFn                                                  taskSubmitter;
        CellPopulateFn                                                cellPopulator;
        uint64_t                                                      surfaceGeneration = 0u;
    };

} // namespace sky::vegetation
