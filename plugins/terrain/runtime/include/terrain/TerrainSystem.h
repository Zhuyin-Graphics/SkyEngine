//
// Created on 2026/09/22.
//

#pragma once

#include <framework/world/World.h>

#include <terrain/TerrainAsset.h>
#include <terrain/TerrainField.h>
#include <terrain/TerrainGenerator.h>
#include <terrain/TerrainRegion.h>
#include <terrain/TerrainSystemInterface.h>
#include <terrain/TerrainTileKey.h>

#include <core/async/Task.h>

#include <atomic>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace sky::ai {
    class TerrainNavigationBridge;
} // namespace sky::ai

namespace sky::terrain {

    using TaskSubmitFn  = std::function<void(const CounterPtr<Task> &)>;
    using TileLodReadFn = std::function<bool(const TerrainAssetPtr &, const TerrainTileBulkDesc &, uint32_t, TerrainLodPayload &)>;

    // Off-thread tile-LOD prefetch: reads a single LOD slice from product bulk or copies an in-memory tile.
    class TerrainTileLoadTask : public Task {
    public:
        void Setup(const TerrainTilePayload *payload, uint32_t inLod, uint64_t inGeneration = 0u)
        {
            source = payload;
            sourceAsset.reset();
            bulkReader = {};
            lod        = inLod;
            generation = inGeneration;
            copy       = {};
            succeeded.store(false, std::memory_order_relaxed);
            finished.store(false, std::memory_order_relaxed);
        }

        void SetupBulk(TerrainAssetPtr     asset,
                       TerrainTileBulkDesc inDesc,
                       uint32_t            inLod,
                       TileLodReadFn       inReader     = {},
                       uint64_t            inGeneration = 0u)
        {
            source      = nullptr;
            sourceAsset = std::move(asset);
            bulkDesc    = std::move(inDesc);
            bulkReader  = std::move(inReader);
            lod         = inLod;
            generation  = inGeneration;
            copy        = {};
            succeeded.store(false, std::memory_order_relaxed);
            finished.store(false, std::memory_order_relaxed);
        }

        uint32_t                 GetLod() const { return lod; }
        uint64_t                 GetGeneration() const { return generation; }
        const TerrainLodPayload &GetCopy() const { return copy; }
        bool                     IsFinished() const { return finished.load(std::memory_order_acquire); }
        bool                     Succeeded() const { return succeeded.load(std::memory_order_acquire); }

    protected:
        bool DoWork() override;

    private:
        const TerrainTilePayload *source = nullptr;
        TerrainAssetPtr           sourceAsset;
        TerrainTileBulkDesc       bulkDesc;
        TileLodReadFn             bulkReader;
        uint32_t                  lod        = 0;
        uint64_t                  generation = 0u;
        TerrainLodPayload         copy;
        std::atomic_bool          finished{false};
        std::atomic_bool          succeeded{false};
    };

    // Per-world terrain runtime: owns the field + manifest and pages per-tile LODs around a focus position.
    class TerrainSystem : public IWorldSubSystem, public ITerrainSystem {
    public:
        using TaskSubmitFn  = sky::terrain::TaskSubmitFn;
        using TileLodReadFn = sky::terrain::TileLodReadFn;

        TerrainSystem();
        ~TerrainSystem() override;

        static constexpr std::string_view NAME = "Terrain";

        // Initializes metadata + tile manifest from an in-memory terrain payload (procedural or unit tests).
        bool Setup(const TerrainAssetData &data);
        // Initializes metadata + tile manifest from a cooked terrain asset and streams LOD slices via ReadBulk.
        bool Setup(const TerrainAssetPtr &asset);
        void OnTerrainChanged();

        void SetStreamingEnabled(bool enable) { streamingEnabled = enable; }
        void SetStreamingFocus(const Vector3 &position) { focus = position; }
        // Base (LOD0) radii; LOD q pages within [load * 2^(q-1), load * 2^q) with unload * 2^q hysteresis.
        void SetStreamingRadii(float load, float unload) { loadRadius = load; unloadRadius = unload; }
        void SetLoadBudget(uint32_t tilesPerTick) { loadBudgetPerTick = tilesPerTick; }
        void SetGenerationEnabled(bool enable) { generationEnabled = enable; }
        void SetGenerateConfig(const TerrainGenerateConfig &config) { generateConfig = config; }
        void SetMaterialConfig(const TerrainMaterialConfig &config);
        const TerrainMaterialConfig &GetMaterialConfig() const { return materialConfig; }

        // Optional execution and read hooks for deterministic scheduling and failure testing.
        void SetTaskSubmitter(TaskSubmitFn submitter) { taskSubmitter = std::move(submitter); }
        void SetTileLodReader(TileLodReadFn reader) { tileLodReader = std::move(reader); }

        uint32_t GetLoadedTileCount() const override { return static_cast<uint32_t>(loadedTiles.size()); }
        uint32_t GetLoadedLodCount(uint32_t lod) const;
        uint32_t GetPendingLoadCount() const { return static_cast<uint32_t>(pendingLoads.size()); }
        uint32_t GetFailedLoadCount() const { return static_cast<uint32_t>(failedLoads.size()); }
        bool     IsTileLoaded(const TerrainTileCoord &coord, uint32_t lod) const;
        bool     IsTileLoadFailed(const TerrainTileCoord &coord, uint32_t lod) const;

        const std::unordered_set<TileLodKey, TileLodHash> &GetLoadedTiles() const { return loadedTiles; }

        const ITerrainField &GetField() const override { return field; }
        const TerrainMeta &GetMeta() const override { return field.GetMeta(); }
        const TerrainTileManifest &GetManifest() const override { return manifest; }

        // Iterates resident LOD0 tile geometry over a world-space bounds. Returns false if any
        // overlapping tile has no resident LOD0 data (caller can defer/retry).
        bool SampleRegionLod0(const AABB &bounds, ITerrainRegionSink &sink) const override;

        bool ConsumeResidencyDelta(std::vector<TerrainTileLodRef> &added,
                                   std::vector<TerrainTileLodRef> &removed) override;
        bool GetLoadedTileLodData(const TerrainTileCoord &coord, uint32_t lod, TerrainRenderTileLodData &outData) const override;

        // Publishes any pending incremental tile-LOD changes to the registered ITerrainRenderSink (if any).
        void PublishRenderSnapshot();

        void AddChangeListener(ITerrainChangeListener *listener) override;
        void RemoveChangeListener(ITerrainChangeListener *listener) override;
        void NotifyTilesChanged(const std::vector<TerrainTileCoord> &coords) override;

        void Tick(float time) override;
        void UpdateStreaming();

    private:
        void OnAttachToWorld(World &world) override;
        void OnDetachFromWorld(World &world) override;
        void CancelPendingAndBumpGeneration();
        void EnsureNavigationBridge();
        void SubmitTask(const CounterPtr<Task> &task);
        bool DecodeTileLodData(const TerrainTileCoord &coord, uint32_t lod, const TerrainLodPayload &payload, TerrainRenderTileLodData &outData) const;

        float LodOuterLoad(uint32_t lod) const { return loadRadius * static_cast<float>(1u << lod); }
        float LodOuterUnload(uint32_t lod) const { return unloadRadius * static_cast<float>(1u << lod); }
        float LodInnerLoad(uint32_t lod) const { return lod == 0 ? 0.f : LodOuterLoad(lod - 1u); }

        TerrainField        field;
        TerrainTileManifest manifest;

        std::vector<ITerrainChangeListener *> changeListeners;

        TerrainAssetPtr                                                                   sourceAsset;
        std::unordered_map<TerrainTileCoord, const TerrainTilePayload *, TerrainTileHash> availableTiles;
        std::unordered_map<TerrainTileCoord, TerrainTileBulkDesc, TerrainTileHash>        availableBulkTiles;
        std::unordered_set<TerrainTileCoord, TerrainTileHash>                             holeTiles;
        std::unordered_set<TileLodKey, TileLodHash>                                       loadedTiles;
        std::unordered_map<TileLodKey, TerrainRenderTileLodData, TileLodHash>             loadedLodData;

        std::vector<TerrainTileLodRef> pendingAdded;
        std::vector<TerrainTileLodRef> pendingRemoved;
        std::vector<TileLodKey>        renderPendingAdded;
        std::vector<TerrainTileLodRef> renderPendingRemoved;
        std::unordered_map<TileLodKey, CounterPtr<TerrainTileLoadTask>, TileLodHash>      pendingLoads;
        std::unordered_set<TileLodKey, TileLodHash>                                       failedLoads;

        std::unordered_map<TerrainTileCoord, TerrainTilePayload, TerrainTileHash>         generatedTiles;
        std::unordered_map<TerrainTileCoord, CounterPtr<TerrainTileGenerateTask>, TerrainTileHash> pendingGenerates;

        TaskSubmitFn          taskSubmitter;
        TileLodReadFn         tileLodReader;
        uint64_t              assetGeneration = 0u;

        TerrainGenerateConfig generateConfig;
        TerrainMaterialConfig materialConfig;
        uint64_t              renderRevision      = 0u;
        bool                  renderResetPending  = false;
        bool                  renderConfigDirty   = false;
        ITerrainRenderSink   *lastSubmittedSink   = nullptr;
        bool     generationEnabled = false;
        bool     hasData          = false;
        bool     streamingEnabled = false;
        Vector3  focus;
        float    loadRadius        = 128.f;
        float    unloadRadius      = 192.f;
        uint32_t loadBudgetPerTick = 4;

        World                                     *attachedWorld = nullptr;
        std::unique_ptr<ai::TerrainNavigationBridge> navBridge;
    };

} // namespace sky::terrain
