# terrain Specification

## Purpose

Define SkyEngine's render-agnostic terrain interface (`engine/terrain`: `Terrain`), plugin asset, procedural generation, and LOD-aware streaming runtime (`plugins/terrain`: `Terrain.Static`, `TerrainRender`), offline builder (`TerrainBuilder.Static` / `SkyTerrain.Builder`), and cross-subsystem physics and navigation bridges (`TerrainPhysics`, `NavigationTerrain`), governed by `SKY_BUILD_TERRAIN`.
## Requirements
### Requirement: Render-Agnostic Terrain Interface, World Addressing & CPU Queries

`engine/terrain` (`Terrain`, STATIC, linking only `Framework` with zero Aurora or RHI dependencies) SHALL define `TerrainMeta` (tile vertex size, meters-per-vertex resolution, 16-bit unorm or 32-bit float height format, `heightScale`, `heightOffset`, tile counts, world origin, and per-tile LOD count), deterministic conversions between world positions, `TerrainTileCoord`, local texel offsets, and halved per-LOD resolutions, plus `ITerrainField`, `ITerrainSystem`, `ITerrainChangeListener`, and `TerrainRaycastHit`. `TerrainField` SHALL expose non-render CPU queries over loaded tiles for bilinearly interpolated world height (`sample * heightScale + heightOffset`), finite-difference unit normals, splatmap layer weights, and raycasts, explicitly reporting unavailable data for unloaded tiles or hole (`hasData = false`) entries rather than fabricating values.

#### Scenario: Core builds without rendering and CPU queries decode heights while reporting holes and unloaded tiles

- **WHEN** `Terrain` compiles without Aurora/RHI headers and CPU callers query heights, normals, splat weights, or ray intersections across loaded, unloaded, and hole tiles
- **THEN** loaded tiles return interpolated world heights (`sample * heightScale + heightOffset`), unit normals, and ray hits, while unloaded and hole tiles explicitly report no data available

### Requirement: Tiled Multi-LOD Terrain Assets, Logic-Only Components & Procedural Generation

`plugins/terrain` (`Terrain.Static` / `TerrainRender`) SHALL provide binary round-trippable `TerrainAsset` carrying `TerrainMeta`, an addressable tile manifest (coordinate, bounds, height range, available LODs, and `hasData` hole flag), per-tile multi-level halved LOD chains (`tileSize >> L`), and RGBA8 splatmap tiles (`ceil(layerCount / 4)` per terrain tile), alongside plain-data reflected `TerrainComponent` (`TerrainComponentData`) and render-free clipmap `TerrainLodDesc` data. `TerrainTileGenerateTask` and `TerrainBuilder.Static` / `SkyTerrain.Builder` SHALL share one render-free, off-thread, deterministic seeded world-space generator (layered noise with octaves, frequency, amplitude, lacunarity, gain, optional domain warp and ridged layers; normalized slope/height splatmap rules; and LOD0-downsampled coarse LODs) producing seamless, byte-identical tiles offline and on demand regardless of order or concurrency.

#### Scenario: Seeded generator produces seamless order-independent LOD chains identically offline and on demand

- **WHEN** adjacent tiles are generated offline via `SkyTerrain.Builder` and on demand during runtime streaming in different orders or concurrently with the same seed and `TerrainGenerateConfig`
- **THEN** shared tile borders match seamlessly, every tile's height, normalized RGBA8 splatmap, and halved LOD chain are byte-identical across offline and runtime modes, and `TerrainAsset` binary serialization round-trips without loss

### Requirement: Per-World LOD-Aware Proximity Paging & Asynchronous Prefetch

`TerrainSystem` (`IWorldSubSystem`, `ITerrainSystem`) SHALL isolate tile manifests, loaded `(coord, lod)` sets, and pending sets per World, paging each LOD level within growing per-LOD annuli using load/unload radius hysteresis around a settable focus position while never loading `hasData = false` hole tiles. `TerrainTileLoadTask` SHALL prepare or generate tile payloads asynchronously off-tick, apply completed payloads on the main thread within a configurable per-tick budget, cancel pending loads that drift beyond the unload radius before application, tolerate missing payloads without error, and invalidate loaded tiles whenever terrain data or manifests change.

#### Scenario: LOD-aware hysteresis paging enforces per-tick apply budgets, cancels drifted loads, and isolates Worlds

- **WHEN** streaming focus moves across LOD annuli in two independent Worlds with more tiles finishing prefetch than the per-tick budget and a pending tile drifting outside unload radius
- **THEN** near tiles load LOD0 while far annuli load coarser LODs, tiles within the hysteresis band remain stable, at most the per-tick budget applies per frame, drifted pending loads cancel cleanly, and paging in one World never alters the other

### Requirement: Cross-Subsystem Physics Collision & Navigation Geometry Bridges

`TerrainPhysics` (`TerrainCollisionLayer`, linking `Terrain.Static`, `Physics`, and `Framework`) SHALL create and destroy one static full-resolution LOD0 physics collider per loaded terrain tile in lockstep with tile load/unload, scoped per World without referencing render clipmap LODs and operable at game runtime. `NavigationTerrain` (`TerrainGeometryProvider`, `TerrainNavRebuildCoordinator`, `TerrainNavigationBridge`, linking `Navigation`, `Terrain`, and `Framework`) SHALL emit upward-wound world-space LOD0 triangles clipped at quad granularity to `INaviGeometrySink`, report incomplete coverage when overlapping LOD0 tiles are non-resident, and drive incremental navigation tile rebuilds via `ITerrainChangeListener`.

#### Scenario: Tile load/unload syncs full-resolution physics colliders and LOD0 navigation rebuilds per World

- **WHEN** terrain tiles load, change, or unload in a World hosting physics and navigation subsystems
- **THEN** `TerrainCollisionLayer` adds/removes matching full-resolution static colliders isolated to that World without render dependencies, and `TerrainGeometryProvider` emits clipped upward-wound LOD0 quads triggering incremental nav rebuilds on tile edits

### Requirement: Aurora terrain render feature processor

The aurora render layer SHALL provide a terrain feature processor that participates in the aurora scene lifecycle, pulls terrain render data from the core terrain sub-system each frame, and owns all terrain GPU resources.

#### Scenario: Register terrain feature

- **WHEN** the aurora terrain render module is initialized
- **THEN** a terrain feature processor SHALL be available to aurora scenes without the core terrain module referencing any render type

#### Scenario: Consume core terrain data

- **WHEN** the feature processor updates
- **THEN** it SHALL obtain terrain metadata, the visible tile set, and tile payloads from the core terrain sub-system

### Requirement: Per-LOD GPU heightmap and splatmap atlas

The render layer SHALL build and maintain per-LOD GPU atlases of terrain heightmap and splatmap tiles from the core tile payloads, updating them as tiles and their LODs are streamed in and out.

#### Scenario: Upload a newly loaded tile LOD

- **WHEN** a terrain tile LOD becomes loaded in the core sub-system
- **THEN** the render layer SHALL make that LOD's height and splat data available in the corresponding LOD atlas

#### Scenario: Release an unloaded tile LOD

- **WHEN** a terrain tile LOD is unloaded from the core sub-system
- **THEN** the render layer SHALL release or reuse that LOD's atlas region

#### Scenario: Far ring samples a coarse LOD

- **WHEN** a clipmap ring maps to a coarse tile LOD
- **THEN** the render layer SHALL sample that LOD's atlas for the ring's blocks

### Requirement: Clipmap LOD geometry and instanced rendering

The render layer SHALL own the terrain LOD geometry (clipmap block mesh, per-level layout, snap-to-grid camera tracking) and SHALL render visible blocks using instanced draws within the aurora scene.

#### Scenario: Render clipmap around the camera

- **WHEN** a scene with terrain is rendered
- **THEN** the render layer SHALL draw the clipmap levels centered on the camera using instanced block draws

### Requirement: LOD crack stitching

The render layer SHALL stitch seams between adjacent clipmap LOD levels and between adjacent tiles rendered at different LOD, using a skirt-based stitch by default and SHALL support vertex geomorphing as an optional smoothing technique, so that differing vertex spacing does not produce visible cracks or abrupt popping.

#### Scenario: Skirt stitch at LOD boundaries

- **WHEN** two adjacent LOD levels with different vertex spacing meet
- **THEN** the render layer SHALL hide the seam with a downward skirt generated along the block edges

#### Scenario: Optional geomorph smoothing

- **WHEN** geomorphing is enabled
- **THEN** coarse-level vertices SHALL blend toward the finer neighbor's height so the transition does not pop

#### Scenario: Tile LOD adjacency

- **WHEN** two adjacent tiles are rendered at different LODs
- **THEN** their shared edge SHALL be stitched with the same technique used at clipmap ring boundaries

#### Scenario: Stitch does not affect query or collision

- **WHEN** a LOD seam is stitched for rendering
- **THEN** the terrain core data, CPU queries, and collision SHALL be unaffected and remain LOD-independent

### Requirement: Data-level seam continuity

The terrain core SHALL ensure adjacent tiles are seam-free at the data level by sampling continuous fields in world space and sharing boundary samples, so render stitching only has to handle geometry LOD transitions.

#### Scenario: Shared boundary samples

- **WHEN** two adjacent tiles are generated independently
- **THEN** their shared boundary samples SHALL be equal

#### Scenario: Sampling across tile borders

- **WHEN** a query or finite difference crosses a tile border
- **THEN** it SHALL produce a continuous result (no seam) using the shared boundary samples

### Requirement: Terrain material and technique binding

The render layer SHALL bind the terrain material and techniques (color, depth, shadow) to the terrain draws, including height scale/offset, layer colors, and splatmap sampling.

#### Scenario: Bind terrain material

- **WHEN** the terrain draws are recorded
- **THEN** the configured terrain material and its techniques SHALL be bound with the terrain material parameters

### Requirement: Render-agnostic core handoff

The core terrain module SHALL NOT reference the aurora render layer or any GPU type; the handoff from core to render SHALL be plain data and identifiers only.

#### Scenario: Core has no aurora dependency

- **WHEN** the core terrain module is linked without the aurora render layer
- **THEN** it SHALL compile and link successfully

### Requirement: GPU-driven terrain node

The render layer SHALL support a GPU-driven path where per-block/per-tile visibility, LOD selection, instance compaction, and indirect draw arguments are computed on the GPU from CPU-provided residency and LOD data; the core SHALL provide an incremental residency change (added/removed tile-LOD entries) so GPU residency data updates incrementally.

#### Scenario: GPU selects and draws blocks

- **WHEN** a GPU-driven terrain frame is rendered
- **THEN** block/tile culling and LOD selection SHALL run on the GPU and produce indirect draw arguments, without the CPU iterating per block or per instance

#### Scenario: Incremental residency update

- **WHEN** streaming adds or removes tile-LOD entries
- **THEN** the render layer SHALL update the GPU resident tile data incrementally from the core's residency change delta

#### Scenario: CPU-driven fallback

- **WHEN** a backend lacks compute/indirect support (or the fallback is selected)
- **THEN** the render layer SHALL render terrain via the CPU-driven path

#### Scenario: GPU-driven does not affect core

- **WHEN** terrain is rendered GPU-driven
- **THEN** core data, CPU queries, and collision SHALL be unaffected (LOD independence)

