# vegetation Specification

## Purpose

Define SkyEngine's render- and terrain-agnostic vegetation interface (`engine/vegetation`: `Vegetation`), plugin asset/metadata, deterministic placement, and cell-streaming implementation (`plugins/vegetation`: `Vegetation.Assets.Static`, `Vegetation.Metadata`, `Vegetation.Static`, `VegetationRender`), offline builder (`SkyVegetation.Builder`), optional terrain LOD0 surface bridge (`VegetationTerrain`: `TerrainSurfaceProvider`), and Aurora GPU-populated foliage rendering, governed by `SKY_BUILD_VEGETATION`.
## Requirements
### Requirement: Render- and Terrain-Agnostic Vegetation Interface & Surface Provider Seam

`engine/vegetation` (`Vegetation`, STATIC, linking only `Framework` with zero `render/`, `rhi/`, or `engine/terrain` dependencies) SHALL define `VegetationSpecies`, `VegetationBiome`, `VegetationPalette`, `VegetationPlacementConfig`, `VegetationInstance`, `IVegetationSystem`, plain-data render handoff (`VegetationRenderCell`, `IVegetationRenderAdaptor`, `Singleton<VegetationRenderFactory>`), and the abstract `IVegetationSurfaceProvider` / `IVegetationSurfaceListener` contract supplying world-space height, slope/normal, layer weights (`VegetationSurfaceSample`), streaming cell bounds/ranges, and region-change notifications. Vegetation placement and streaming SHALL consume surfaces exclusively through `IVegetationSurfaceProvider`, operating identically against synthetic or terrain providers and reporting surface unavailability rather than fabricating data when no provider is registered.

#### Scenario: Vegetation core builds without terrain or render headers and runs against a synthetic surface provider

- **WHEN** `Vegetation` compiles without Aurora or `engine/terrain` dependencies and runs with a synthetic `IVegetationSurfaceProvider` (or with no provider registered)
- **THEN** placement, streaming, and plain-data render handoff operate cleanly against the synthetic provider, and absent providers report unavailability without fabricating samples

### Requirement: Biomes, Palettes, Density Maps, Authored Instances & Deterministic Placement

`plugins/vegetation` (`Vegetation.Assets.Static` / `Vegetation.Metadata` / `Vegetation.Static` / `VegetationRender`) SHALL provide `VegetationAsset` v2 (retiring v1 completely): the `SPRD v3` Header SHALL store `version = 2`, `VegetationPlacementConfig` (including `exclusion` boxes/corridors), `VegetationPalette` (encoding `species.mesh` as 16-byte raw `Uuid` rather than ASCII text), `densityMapDescriptors` (`origin, resolution, sizeX, sizeY, bulkOffset, bulkSize`), and `instanceCount`/`instancesBulkOffset`/`instancesBulkSize`, while all world-space `VegetationDensityMap` buffers and authored `VegetationInstance` buffers SHALL reside strictly in `SPRD v3` Bulk validated by `ValidateProductBulk`. `Vegetation.Metadata` SHALL register reflected `VegetationComponent` (`VegetationComponentData`, omitting unused raw `source` UUID, reading instances via `AssetBase::ReadBulk`) and the `"Vegetation"` persistent world-subsystem schema (`VegetationRender` registering its runtime factory in `WorldSubSystemRegistry`). `SkyVegetation.Builder` (`plugins/vegetation/builder`, gated by `SKY_DEVELOP`) SHALL own reflected JSON authoring codecs for `.vegetation` sources (`VegetationSourceData` carrying full `config`, `exclusion`, `palette`, density maps, and authored instances, rejecting invalid JSON types fail-closed without shipping authoring JSON code inside `Vegetation.Metadata`) and cook them into Bulk-split `SPRD v3` `Vegetation` products while recording every `species.mesh` UUID via `AddRuntimeDependency`. Procedural placement SHALL evaluate deterministically in world space from the surface provider's highest-detail height, slope, and layer weights combined with biome gating rules, density maps, distance density LOD bands, and seed (producing identical distributions regardless of evaluation order), substituting authored `VegetationInstance` lists in cells that contain them while keeping procedural placement elsewhere, and exposing render-free gameplay presence/density queries.

#### Scenario: SkyVegetation.Builder cooks Bulk-split Vegetation v2 products with raw mesh UUIDs and runtime deps

- **WHEN** `SkyVegetation.Builder` cooks a `.vegetation` source with biomes, species mesh references, exclusion masks, density maps, and authored instances, and `VegetationComponent` loads the product
- **THEN** density maps and instances live strictly in `SPRD v3` Bulk (retiring v1), `species.mesh` UUIDs are recorded as runtime product dependencies in `SPRD v3` and `catalog.bin`, `VegetationComponent` loads instances via `ReadBulk`, and `"Vegetation"` registers cleanly in `WorldSubSystemRegistry`

### Requirement: Per-World Focus-Driven Cell Paging, Distance Density LOD & Async Prefetch

`VegetationSystem` (`IWorldSubSystem`, `IVegetationSurfaceListener`, `IVegetationSystem`) SHALL isolate biome configuration, cells, and placement state per World, paging provider-bounded cells around a settable focus position using load/unload radius hysteresis when surface data is resident, selecting per-cell distance density LOD bands with blended fades across band boundaries, preparing cell inputs asynchronously off-tick via `VegetationCellTask` (always marking `finished` on failed cell preparation so failed tasks are reaped cleanly without permanently stranding cells, recording failed cell keys in generation-bound `failedCells` to prevent unbounded per-tick retry loops until `SetSurfaceProvider`/`SetPalette`/`SetPlacementConfig`/`SetInstances`/`NotifyRegionChanged`/`OnDetachFromWorld` clears them, and exposing `SetTaskSubmitter`/`SetCellPopulator` seams for deterministic task execution), applying completed cells on the main thread within a configurable per-tick budget, and invalidating overlapping cells on `IVegetationSurfaceListener` notifications.

#### Scenario: Async cell paging applies within budget, blends density LOD bands, and isolates multiple Worlds

- **WHEN** focus moves across cells in two independent Worlds with more cells completing off-tick preparation than the per-tick budget allows
- **THEN** cells inside the hysteresis band stay resident without thrashing, distant bands reduce and blend density smoothly, at most the per-tick budget applies per frame, and cell state remains isolated per World

### Requirement: Optional Terrain LOD0 Surface Bridge

`VegetationTerrain` (`TerrainSurfaceProvider`, linking `Vegetation`, `Terrain`, and `Framework`) SHALL implement `IVegetationSurfaceProvider` from terrain LOD0 samples and tile addressing (aligning vegetation streaming cells to terrain tiles and never sampling render clipmap LODs) and forward `ITerrainChangeListener` terrain tile edits as `IVegetationSurfaceListener` notifications to invalidate affected vegetation cells, while remaining entirely optional to `Vegetation` and `Vegetation.Static`.

#### Scenario: Terrain LOD0 drives cell alignment and tile edits invalidate overlapping vegetation cells

- **WHEN** `TerrainSurfaceProvider` binds a World's terrain LOD0 field to `VegetationSystem` and a terrain tile is subsequently modified
- **THEN** vegetation samples terrain LOD0 height, slope, and splat weights aligned to terrain tiles, and the terrain tile edit invalidates and re-evaluates overlapping vegetation cells

### Requirement: Aurora Vegetation Feature Processor, Render Adaptor Seam & GPU Population

The Aurora vegetation render layer (`Vegetation.RenderFeature.Static`, `Vegetation.Adaptor`, `Vegetation.AuroraRender`) SHALL register its adaptor via `std::shared_ptr<VegetationRenderFactory::Impl>` through `Vegetation`'s plain-data render factory seam so factory lifetimes remain safe across DLL heap boundaries (keeping `Vegetation`, `Vegetation.Static`, and `Vegetation.RenderFeature.Static` strictly free of `Framework`/`Aurora.Adaptor.Static` and keeping `Vegetation.Adaptor` linking only `Vegetation.RenderFeature.Static`, `Aurora.WorldBridge.Interface`, and `Framework`, with `configs/modules.json` / `configs/modules_editor.json` declaring `Vegetation.AuroraRender` as an optional dependency of `SandboxModule` and vegetation shader companions conforming to `ParseShaderCompanion`), provide a scene feature processor pulling cell bounds, biome/palette parameters, density data, and surface handles from `VegetationSystem`, and populate vegetation instances on the GPU from cell density and biome fields without requiring CPU-side GPU allocations in core.

#### Scenario: GPU vegetation population consumes plain core data through the replaceable adaptor seam

- **WHEN** `VegetationRender` initializes and renders resident vegetation cells (or an alternative `IVegetationRenderAdaptor` is registered)
- **THEN** `Vegetation` builds and runs without Aurora/GPU headers, the feature processor generates instances on the GPU from plain cell handoff data, and alternative adaptors work through the same seam unchanged

### Requirement: Instanced/Billboard Tiers, Wind/Character Deformation, Foliage Pass & GPU Culling

The Aurora vegetation render layer SHALL draw near cells as instanced meshes and far cells as merged/billboard patches with blended density LOD fade across tier boundaries, apply global wind-field deformation and bounded-actor character displacement from interaction buffers, render in a dedicated foliage-lit pass (blade attenuation, translucency, and shadow participation), and perform conservative inflated-bounds cell frustum/distance culling plus GPU per-instance frustum culling emitting per-cell indirect draws (skipping zero-instance cells) without affecting core cell residency or presence/density queries.
- `VegetationRenderFeature` SHALL normalize directional lights marked `aurora::RenderLightUnit::PHOTOMETRIC` by `1.f / aurora::PHYSICAL_LUMINANCE_SCALE` so foliage illumination matches physical EV100 scene lighting.
- `VegetationRenderFeature` SHALL suppress duplicate inline height fog (`baseParams.medium.x = 0.f`) whenever `viewStage.sceneMediumPassActive` (or `bb && bb->sceneMediumPassActive`) is true so Weather's `EnvironmentRenderFeature` applies scene fog/atmosphere once over foliage depth.
- `VegetationPass` (`gVegetation`) SHALL expose `FLOAT4 exposure` (`{preExposure, invPreExposure, 0, 0}`) populated from `SceneBlackboard::frameExposure` (falling back to `viewStage.preExposure` / `viewStage.invPreExposure`), and `VegetationFoliage.slang` SHALL scale final shaded foliage RGB by `preExposure` (defaulting to `1.0` when `<= 0`) clamped to `[0.0, 65000.0]`.

#### Scenario: Vegetation normalizes photometric sun light, avoids duplicate Weather fog, and applies Frame Pre-Exposure

- **WHEN** `VegetationRenderFeature` builds a foliage pass with a `PHOTOMETRIC` directional sun light (`120,000 lux`), active Weather medium (`sceneMediumPassActive = true`), and non-unit `preExposure`
- **THEN** `VegetationPassParams::sunDirection.w` carries `120000 / PHYSICAL_LUMINANCE_SCALE`, `VegetationPassParams::medium.x` is zeroed to suppress duplicate inline fog, `VegetationPassParams::exposure.xy` carries `{preExposure, invPreExposure}`, and `VegetationFoliage.slang` emits pre-exposed FP16-safe radiance

### Requirement: Fail-Safe VegetationComponent Hot-Reload Error Reporting & Instance Retention

`VegetationComponent` (`plugins/vegetation/runtime/include/vegetation/components/VegetationComponent.h` / `src/components/VegetationComponent.cpp`) SHALL surface load and bulk-read failures explicitly and preserve existing live vegetation state when a hot-reloaded asset is corrupt or unreadable:
- `VegetationComponent` SHALL expose `const std::string &GetLastLoadError() const noexcept` recording the latest asset-resolution or bulk-instance-read error (cleared when a valid asset is applied or the component is reset/detached).
- When `assetSlot.ConsumeIfReady(...)` reports a failed load (`assetSlot.HasFailed()`), `VegetationComponent` SHALL record the diagnostic in `lastLoadError`, log an error (`LOG_E`), and leave existing `VegetationSystem` palette, placement config, and live instances unchanged.
- When `loaded->Data().instanceCount > 0` and `ReadVegetationInstances(*loaded, loaded->Data(), instances)` returns `false` while `loaded->Data().instances.empty()`, `VegetationComponent` SHALL log an error (`LOG_E`), record a descriptive diagnostic in `lastLoadError`, and return WITHOUT mutating `VegetationSystem` (never silently wiping live vegetation with an empty instance array).
- When `loaded->Data().instanceCount == 0` (legitimately empty vegetation asset) or `ReadVegetationInstances(...)` succeeds (or inline non-bulk `loaded->Data().instances` is populated), `VegetationComponent` SHALL apply palette, placement config, and instances to `VegetationSystem` and clear `lastLoadError`.

#### Scenario: Corrupt hot-reloaded vegetation bulk preserves existing live instances and surfaces diagnostic error

- **WHEN** `VegetationComponent` has loaded valid v1 vegetation instances into `VegetationSystem` and then hot-reloads a v2 `VegetationAsset` whose header declares `instanceCount > 0` with corrupt/missing bulk (or a missing/failed asset product)
- **THEN** `VegetationComponent` logs an error, populates `GetLastLoadError()`, and preserves v1's live `VegetationSystem` instances, palette, and config intact until a valid v3 asset is subsequently published and hot-reloaded

