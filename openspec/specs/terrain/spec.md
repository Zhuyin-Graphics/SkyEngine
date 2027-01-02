# terrain Specification

## Purpose

Define SkyEngine's render-agnostic terrain interface (`engine/terrain`: `Terrain`), plugin asset/metadata, procedural generation, and LOD-aware streaming runtime (`plugins/terrain`: `Terrain.Assets.Static`, `Terrain.Metadata`, `Terrain.Static`, `TerrainRender`), offline builder (`TerrainBuilder.Static` / `SkyTerrain.Builder`), cross-subsystem physics and navigation bridges (`TerrainPhysics`, `NavigationTerrain`), and Aurora clipmap/GPU-driven terrain rendering, governed by `SKY_BUILD_TERRAIN`.
## Requirements
### Requirement: Render-Agnostic Terrain Interface, World Addressing & CPU Queries

`engine/terrain` (`Terrain`, STATIC, linking only `Framework` with zero Aurora or RHI dependencies) SHALL define `TerrainMeta` (tile vertex size, meters-per-vertex resolution, 16-bit unorm or 32-bit float height format, `heightScale`, `heightOffset`, tile counts, world origin, and per-tile LOD count), deterministic conversions between world positions, `TerrainTileCoord`, local texel offsets, and halved per-LOD resolutions, plus `ITerrainField`, `ITerrainSystem`, `ITerrainChangeListener`, and `TerrainRaycastHit`. `TerrainField` SHALL expose non-render CPU queries over loaded tiles for bilinearly interpolated world height (`sample * heightScale + heightOffset`), finite-difference unit normals, splatmap layer weights, and raycasts, explicitly reporting unavailable data for unloaded tiles or hole (`hasData = false`) entries rather than fabricating values.

#### Scenario: Core builds without rendering and CPU queries decode heights while reporting holes and unloaded tiles

- **WHEN** `Terrain` compiles without Aurora/RHI headers and CPU callers query heights, normals, splat weights, or ray intersections across loaded, unloaded, and hole tiles
- **THEN** loaded tiles return interpolated world heights (`sample * heightScale + heightOffset`), unit normals, and ray hits, while unloaded and hole tiles explicitly report no data available

### Requirement: Tiled Multi-LOD Terrain Assets, Logic-Only Components & Procedural Generation

`plugins/terrain` (`Terrain.Assets.Static` / `Terrain.Metadata` / `Terrain.Static` / `TerrainRender`) SHALL provide `TerrainAsset` v2 (retiring v1 completely): the `SPRD v3` Header SHALL carry `version = 2`, `TerrainMeta`, the addressable `TerrainTileManifest` (coordinate, bounds, height range, available LODs, and serialized `hasData` hole flag), and per-tile per-LOD Bulk slice descriptors (`heightSlice{offset, size}`, `splatSlices[]`), while all per-tile multi-level halved LOD heightmap (`tileSize >> L`) and RGBA8 splatmap (`ceil(layerCount / 4)`) byte buffers SHALL reside strictly in `SPRD v3` Bulk validated by `ValidateProductBulk`. `TerrainSystem::Setup` SHALL retain `TerrainAssetPtr` and `TerrainTileLoadTask` SHALL read only the requested `(coord, lod)` slices on demand via `AssetBase::ReadBulk` rather than keeping all tile payloads inline in RAM. `Terrain.Metadata` SHALL register reflected `TerrainComponent` (`TerrainComponentData`, omitting unused raw `source` UUID) and the `"Terrain"` persistent world-subsystem schema (`TerrainRender` registering its runtime factory in `WorldSubSystemRegistry`). `TerrainTileGenerateTask` (always finalizing `finished` and `succeeded` atomically even on invalid inputs) and `TerrainBuilder.Static` / `SkyTerrain.Builder` (sharing unified `IsValidTerrainHeightFormat`/`TryParseTerrainHeightFormat`/`ValidateTerrainSource` and `bool ToGenerateConfig` that never writes `TerrainHeightFormat::END`, with `TerrainMeta::GetHeightSampleSize()` returning `0` on invalid formats, failing closed on malformed `.terrain` JSON, pre-cast out-of-range `TerrainHeightFormat`, and overflowing `vertexSize * vertexSize` counts) SHALL share one render-free, off-thread, deterministic seeded world-space generator producing seamless, byte-identical tiles offline and on demand regardless of order or concurrency, and `SkyTerrain.Builder` SHALL register a headless `TerrainComponent` cook geometry collector (plus `CollectCookInputs`) in `NaviCookGeometryRegistry`.

#### Scenario: Terrain v2 Bulk split streams requested LOD slices on demand and feeds headless NavMesh baking

- **WHEN** `SkyTerrain.Builder` cooks a `.terrain` asset into `SPRD v3`, `TerrainSystem` pages a subset of `(coord, lod)` tiles from the asset, or `NaviMeshBuilder` bakes navigation over a World with `TerrainComponent`
- **THEN** tile heightmaps and splatmaps live exclusively in `SPRD v3` Bulk (retiring v1), `TerrainTileLoadTask` loads only requested slices via `ReadBulk`, `hasData` persists losslessly, `"Terrain"` registers in `WorldSubSystemRegistry`, and `SkyTerrain.Builder` supplies clipped LOD0 triangles to `NaviCookGeometryRegistry` headlessly

### Requirement: Per-World LOD-Aware Proximity Paging & Asynchronous Prefetch

`TerrainSystem` (`IWorldSubSystem`, `ITerrainSystem`) SHALL isolate tile manifests, loaded `(coord, lod)` sets, and pending sets per World, paging each LOD level within growing per-LOD annuli using load/unload radius hysteresis around a settable focus position while never loading `hasData = false` hole tiles. `TerrainTileLoadTask` SHALL prepare or generate tile payloads asynchronously off-tick (always marking `finished` even on failed bulk reads so `UpdateStreaming()` reaps failed tasks without permanently stranding tiles, recording failed `(coord, lod)` entries in generation-bound `failedLoads` to prevent unbounded per-tick retry loops until `Setup`/`OnTerrainChanged`/`NotifyTilesChanged`/`OnDetachFromWorld` clears them, and exposing `SetTaskSubmitter`/`SetTileLodReader` seams for deterministic task execution and failure injection), apply completed payloads on the main thread within a configurable per-tick budget, cancel pending loads that drift beyond the unload radius before application, tolerate missing payloads without error, and invalidate loaded tiles whenever terrain data or manifests change.

#### Scenario: LOD-aware hysteresis paging enforces per-tick apply budgets, cancels drifted loads, and isolates Worlds

- **WHEN** streaming focus moves across LOD annuli in two independent Worlds with more tiles finishing prefetch than the per-tick budget and a pending tile drifting outside unload radius
- **THEN** near tiles load LOD0 while far annuli load coarser LODs, tiles within the hysteresis band remain stable, at most the per-tick budget applies per frame, drifted pending loads cancel cleanly, and paging in one World never alters the other

### Requirement: Cross-Subsystem Physics Collision & Navigation Geometry Bridges

`TerrainPhysics` (`TerrainCollisionLayer`, linking `Terrain.Static`, `Physics`, and `Framework`) SHALL create and destroy one static full-resolution LOD0 physics collider per loaded terrain tile in lockstep with tile load/unload, scoped per World without referencing render clipmap LODs and operable at game runtime. `NavigationTerrain` (`TerrainGeometryProvider`, `TerrainNavRebuildCoordinator`, `TerrainNavigationBridge`, linking `Navigation`, `Terrain`, and `Framework`) SHALL emit upward-wound world-space LOD0 triangles clipped at quad granularity to `INaviGeometrySink`, report incomplete coverage when overlapping LOD0 tiles are non-resident, and drive incremental navigation tile rebuilds via `ITerrainChangeListener`.

#### Scenario: Tile load/unload syncs full-resolution physics colliders and LOD0 navigation rebuilds per World

- **WHEN** terrain tiles load, change, or unload in a World hosting physics and navigation subsystems
- **THEN** `TerrainCollisionLayer` adds/removes matching full-resolution static colliders isolated to that World without render dependencies, and `TerrainGeometryProvider` emits clipped upward-wound LOD0 quads triggering incremental nav rebuilds on tile edits

### Requirement: Aurora Clipmap Terrain Rendering, Per-LOD Atlases & Crack Stitching

The Aurora terrain render layer (`TerrainRender`, consuming core data solely through plain-data handoffs so `Terrain`/`Terrain.Static` remain free of Aurora/GPU headers) SHALL register a terrain feature processor owning per-LOD GPU heightmap and splatmap atlases updated incrementally as tile LODs stream in/out, own camera-snapped clipmap LOD block geometry rendered via instanced draws, stitch adjacent clipmap rings and differing tile LOD edges via skirts by default (with optional vertex geomorphing) while core world-space generation preserves shared boundary samples for seam-free CPU queries and collision, and bind terrain color/depth/shadow materials and techniques with height scale/offset, layer colors, and splatmap parameters without affecting LOD-independent CPU queries or physics collision.
- `TerrainRenderFeature` SHALL normalize directional lights marked `aurora::RenderLightUnit::PHOTOMETRIC` by `1.f / aurora::PHYSICAL_LUMINANCE_SCALE` so terrain illumination matches physical EV100 scene lighting without 10,000× over-brightening.
- `TerrainRenderFeature` SHALL suppress duplicate inline height fog (`params.medium.x = 0.f`) whenever `viewStage.sceneMediumPassActive` (or `bb && bb->sceneMediumPassActive`) is true so Weather's `EnvironmentRenderFeature` applies height fog and atmospheric scattering exactly once over terrain depth.
- `TerrainPass` (`gTerrain`) SHALL expose `FLOAT4 exposure` (`{preExposure, invPreExposure, 0, 0}`) populated from `SceneBlackboard::frameExposure` (falling back to `viewStage.preExposure` / `viewStage.invPreExposure`), and `TerrainClipmap.slang` SHALL scale final shaded terrain RGB by `preExposure` (defaulting to `1.0` when `<= 0`) clamped to `[0.0, 65000.0]`.

#### Scenario: Terrain normalizes photometric sun light, avoids duplicate Weather fog, and applies Frame Pre-Exposure

- **WHEN** `TerrainRenderFeature` builds an opaque clipmap pass with a `PHOTOMETRIC` directional sun light (`120,000 lux`), active Weather medium (`sceneMediumPassActive = true`), and non-unit `preExposure`
- **THEN** `TerrainPassParams::sunDirection.w` carries `120000 / PHYSICAL_LUMINANCE_SCALE`, `TerrainPassParams::medium.x` is zeroed to suppress duplicate inline fog, `TerrainPassParams::exposure.xy` carries `{preExposure, invPreExposure}`, and `TerrainClipmap.slang` emits pre-exposed FP16-safe radiance

### Requirement: GPU-Driven Terrain Selection, Incremental Residency & CPU Fallback

The Aurora terrain render layer SHALL support a GPU-driven path that computes per-block/per-tile visibility, LOD selection, instance compaction, and indirect draw arguments on the GPU from incremental residency deltas (added/removed tile-LOD entries) provided by `TerrainSystem`, automatically falling back to the CPU-driven instanced path on backends lacking compute/indirect support while leaving core residency, CPU queries, and collision unaffected.

#### Scenario: GPU-driven terrain applies incremental residency deltas with CPU-driven fallback

- **WHEN** streaming adds/removes tile-LOD entries under GPU-driven rendering versus a backend lacking compute/indirect support
- **THEN** GPU residency buffers update incrementally and emit indirect draws without per-block CPU iteration on capable backends, unsupported backends fall back cleanly to CPU-driven rendering, and core data/queries/collision remain unchanged

