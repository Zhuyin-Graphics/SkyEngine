# vegetation Specification

## Purpose

Define SkyEngine's render- and terrain-agnostic vegetation interface (`engine/vegetation`: `Vegetation`), plugin asset, deterministic placement, and cell-streaming implementation (`plugins/vegetation`: `Vegetation.Static`, `VegetationRender`), and optional terrain LOD0 surface bridge (`VegetationTerrain`: `TerrainSurfaceProvider`), governed by `SKY_BUILD_VEGETATION`.
## Requirements
### Requirement: Render- and Terrain-Agnostic Vegetation Interface & Surface Provider Seam

`engine/vegetation` (`Vegetation`, STATIC, linking only `Framework` with zero `render/`, `rhi/`, or `engine/terrain` dependencies) SHALL define `VegetationSpecies`, `VegetationBiome`, `VegetationPalette`, `VegetationPlacementConfig`, `VegetationInstance`, `IVegetationSystem`, plain-data render handoff (`VegetationRenderCell`, `IVegetationRenderAdaptor`, `Singleton<VegetationRenderFactory>`), and the abstract `IVegetationSurfaceProvider` / `IVegetationSurfaceListener` contract supplying world-space height, slope/normal, layer weights (`VegetationSurfaceSample`), streaming cell bounds/ranges, and region-change notifications. Vegetation placement and streaming SHALL consume surfaces exclusively through `IVegetationSurfaceProvider`, operating identically against synthetic or terrain providers and reporting surface unavailability rather than fabricating data when no provider is registered.

#### Scenario: Vegetation core builds without terrain or render headers and runs against a synthetic surface provider

- **WHEN** `Vegetation` compiles without Aurora or `engine/terrain` dependencies and runs with a synthetic `IVegetationSurfaceProvider` (or with no provider registered)
- **THEN** placement, streaming, and plain-data render handoff operate cleanly against the synthetic provider, and absent providers report unavailability without fabricating samples

### Requirement: Biomes, Palettes, Density Maps, Authored Instances & Deterministic Placement

`plugins/vegetation` (`Vegetation.Static` / `VegetationRender`) SHALL provide binary round-trippable `VegetationAsset` (addressable biomes, species palettes carrying mesh/billboard references, scale/rotation jitter, wind response, and density, world-space `VegetationDensityMap` payloads, and authored `VegetationInstance` overrides) and plain-data reflected `VegetationComponent` (`VegetationComponentData`). Procedural placement SHALL evaluate deterministically in world space from the surface provider's highest-detail height, slope, and layer weights combined with biome gating rules, density maps, distance density LOD bands, and seed (producing identical distributions regardless of evaluation order), substituting authored `VegetationInstance` lists in cells that contain them while keeping procedural placement elsewhere, and exposing render-free gameplay presence/density queries.

#### Scenario: Deterministic biome/slope/layer placement round-trips assets and honors authored instance overrides

- **WHEN** a `VegetationAsset` containing biome slope/layer rules, world-space density maps, and authored instances for selected cells is serialized, reloaded, and evaluated twice in different orders
- **THEN** serialization preserves all biomes, palettes, density payloads, and instances losslessly, procedural cells emit identical gated distributions, and cells with authored instances emit those overrides instead

### Requirement: Per-World Focus-Driven Cell Paging, Distance Density LOD & Async Prefetch

`VegetationSystem` (`IWorldSubSystem`, `IVegetationSurfaceListener`, `IVegetationSystem`) SHALL isolate biome configuration, cells, and placement state per World, paging provider-bounded cells around a settable focus position using load/unload radius hysteresis when surface data is resident, selecting per-cell distance density LOD bands with blended fades across band boundaries, preparing cell inputs asynchronously off-tick via `VegetationCellTask`, applying completed cells on the main thread within a configurable per-tick budget, and invalidating overlapping cells on `IVegetationSurfaceListener` notifications.

#### Scenario: Async cell paging applies within budget, blends density LOD bands, and isolates multiple Worlds

- **WHEN** focus moves across cells in two independent Worlds with more cells completing off-tick preparation than the per-tick budget allows
- **THEN** cells inside the hysteresis band stay resident without thrashing, distant bands reduce and blend density smoothly, at most the per-tick budget applies per frame, and cell state remains isolated per World

### Requirement: Optional Terrain LOD0 Surface Bridge

`VegetationTerrain` (`TerrainSurfaceProvider`, linking `Vegetation`, `Terrain`, and `Framework`) SHALL implement `IVegetationSurfaceProvider` from terrain LOD0 samples and tile addressing (aligning vegetation streaming cells to terrain tiles and never sampling render clipmap LODs) and forward `ITerrainChangeListener` terrain tile edits as `IVegetationSurfaceListener` notifications to invalidate affected vegetation cells, while remaining entirely optional to `Vegetation` and `Vegetation.Static`.

#### Scenario: Terrain LOD0 drives cell alignment and tile edits invalidate overlapping vegetation cells

- **WHEN** `TerrainSurfaceProvider` binds a World's terrain LOD0 field to `VegetationSystem` and a terrain tile is subsequently modified
- **THEN** vegetation samples terrain LOD0 height, slope, and splat weights aligned to terrain tiles, and the terrain tile edit invalidates and re-evaluates overlapping vegetation cells

### Requirement: Aurora vegetation feature processor

The aurora render layer SHALL provide a vegetation feature processor that participates in the aurora scene lifecycle, pulls vegetation cell data from the core sub-system each frame, and owns all vegetation GPU resources.

#### Scenario: Register vegetation feature

- **WHEN** the aurora vegetation render module is initialized
- **THEN** a vegetation feature processor SHALL be available to aurora scenes without the core referencing any render type

#### Scenario: Consume core cell data

- **WHEN** the feature processor updates
- **THEN** it SHALL obtain cell bounds, biome/palette parameters, density data, and a surface sampling handle from the core sub-system

### Requirement: Render adaptor seam

The core SHALL define a render adaptor/factory seam and hand over plain data, and the aurora module SHALL register an adaptor implementation via `std::shared_ptr<VegetationRenderFactory::Impl>` so factory lifetimes remain safe across DLL heap boundaries, while `Vegetation.Adaptor` links only core/adaptor render targets (without `Aurora.ShaderCompiler.Static` or `Aurora.Pipeline.Static`), `configs/modules_editor.json` declares `Vegetation.AuroraRender` as an optional dependency of `SandboxModule`, and vegetation shader companions declare valid entry points conforming to `ParseShaderCompanion`.

#### Scenario: Core has no renderer dependency

- **WHEN** the core vegetation module is compiled
- **THEN** it SHALL NOT include or link aurora, render, or RHI types

#### Scenario: Register the aurora adaptor safely across DLL boundaries

- **WHEN** the `Vegetation.AuroraRender` plugin module is initialized in editor or runtime hosts and later shut down
- **THEN** it SHALL register its factory via `std::shared_ptr<VegetationRenderFactory::Impl>` so destruction runs in the allocating DLL, and editor module manifests SHALL declare `Vegetation.AuroraRender` as an optional dependency of `SandboxModule`

#### Scenario: Alternative adaptor

- **WHEN** a different render adaptor implementation is registered
- **THEN** the core SHALL drive it through the same seam without code changes

### Requirement: GPU-driven population

The render layer SHALL generate vegetation instances on the GPU from the density field, consuming plain data handed over by the core, and SHALL NOT require the core to allocate GPU resources.

#### Scenario: Populate on the GPU

- **WHEN** a cell is rendered
- **THEN** its instances SHALL be generated by a GPU population stage from the cell's density and biome parameters

#### Scenario: Core stays GPU-free

- **WHEN** the core vegetation module is linked without the render layer
- **THEN** it SHALL build and run without any GPU resource

### Requirement: Instanced and billboard render tiers

The render layer SHALL render vegetation using instanced meshes for near cells and merged/billboard patches for far cells, with density LOD fade between tiers so transitions are not abrupt.

#### Scenario: Near instanced draws

- **WHEN** a cell is within the near tier distance
- **THEN** its vegetation SHALL be drawn as instanced meshes

#### Scenario: Far merged patches

- **WHEN** a cell is beyond the far tier distance
- **THEN** its vegetation SHALL be drawn as merged/billboard patches with reduced density

#### Scenario: Fade between tiers

- **WHEN** a cell crosses a tier boundary
- **THEN** the transition SHALL be blended rather than a hard swap

### Requirement: Wind deformation

The render layer SHALL apply a global wind field (direction, strength, noise) to per-instance vegetation deformation driven by the core's wind parameters.

#### Scenario: Wind animates vegetation

- **WHEN** the wind parameters are non-zero
- **THEN** vegetation instances SHALL deform according to the wind field

### Requirement: Character interaction

The render layer SHALL bend vegetation near interacting actors using an interaction buffer or texture written with actor position/radius/strength, with a bounded number of interacting actors.

#### Scenario: Vegetation reacts to actors

- **WHEN** an interacting actor moves through a vegetation cell
- **THEN** nearby vegetation SHALL be displaced away from the actor

### Requirement: Foliage-lit dedicated pass

The render layer SHALL render vegetation in a dedicated pass with foliage lighting (blade light attenuation and translucency) and shadow participation, using vegetation techniques/materials.

#### Scenario: Dedicated vegetation pass

- **WHEN** a scene with vegetation is rendered
- **THEN** vegetation SHALL be drawn in its dedicated pass with the foliage lighting model, not as opaque geometry under the standard material

### Requirement: Render-agnostic core handoff

The core vegetation module SHALL NOT reference the aurora render layer or any GPU type; the handoff from core to render SHALL be plain data and identifiers only, delivered through the render adaptor seam.

#### Scenario: Core has no aurora dependency

- **WHEN** the core vegetation module is linked without the aurora render layer
- **THEN** it SHALL compile and link successfully

### Requirement: Vegetation culling

The render layer SHALL cull vegetation at cell and instance granularity: cells SHALL be frustum- and distance-culled using conservative bounds inflated by the maximum vegetation height, and instances SHALL be frustum-culled on the GPU during population with per-cell indirect draw arguments, so fully culled cells emit no draw.

#### Scenario: Frustum-cull cells

- **WHEN** a loaded cell's inflated bounds are outside the camera frustum
- **THEN** the render layer SHALL NOT submit that cell for drawing while keeping it resident

#### Scenario: GPU instance culling

- **WHEN** a cell is drawn
- **THEN** individual instances outside the frustum SHALL be culled on the GPU and excluded from the instance count

#### Scenario: Empty cells emit no draw

- **WHEN** a cell has no instances after culling
- **THEN** its indirect draw SHALL be skipped (zero instances)

#### Scenario: Culling does not affect residency or query

- **WHEN** vegetation is culled for rendering
- **THEN** the core cell residency and presence/density queries SHALL be unaffected

