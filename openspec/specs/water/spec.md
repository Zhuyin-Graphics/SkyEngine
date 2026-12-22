# water Specification

## Purpose
TBD - created by archiving change add-water-system. Update Purpose after archive.
## Requirements
### Requirement: Engine-owned water subsystem layering and simulator-geometry decoupling
Water SHALL live under `engine/water` with isolated `core`, `assets`, `render`, `adaptor`, `adaptor/render`, and `editor` targets. `Water.Interface` SHALL depend only on `Core` and SHALL NOT expose concrete `WaterSession`, `Framework`, or `Aurora` headers. Wave simulation (`IWaterWaveSimulator`, with separate `GerstnerWaveSimulator`, `WaveParticleSimulator`, and `CompositeWaveSimulator` implementations) and surface geometry (`IWaterGeometry`, with `InfiniteOceanGeometry`, `SimpleMeshGeometry`, and `CustomMeshGeometry` implementations) SHALL remain independent, and `WaterSession` SHALL NOT contain `WaveParticle` headers, state, or implementation logic.

#### Scenario: Independent wave simulators and headless build
- **WHEN** `SKY_BUILD_WATER` is disabled or simulators and geometries are used standalone
- **THEN** `GerstnerWaveSimulator` and `WaveParticleSimulator` step and sample independently without geometry, geometries build patches without simulators, and `Water.InterfaceTest` and `WaterTest` remain buildable and runnable

### Requirement: Quadtree/octree ocean LOD, compute meshlet culling, and custom mesh geometry contracts
`InfiniteOceanGeometry` SHALL implement camera-driven 2:1-balanced quadtree/octree LOD (`BuildQuadtreeNodes` / `BuildOctreeNodes` / `GeneratePatch` / `GeneratePatchForView`) with snapped `followCameraXZ` root placement, `edgeStitchMask` / `finerNeighborMask` boundary transitions, and post-balance `[0, w]` frustum culling using displacement-aware `verticalBoundsPadding`, feeding `WaterMeshletCull.slang` GPU frustum/Hi-Z occlusion culling and indirect draws (with CPU soft-meshlet fallback when GPU storage buffers are unavailable). `CustomMeshGeometry` (`WaterGeometryType::CUSTOM_MESH`) SHALL reference an `AuroraMesh` asset UUID with `SimpleMeshSettings` CPU fallback.

#### Scenario: Balanced ocean LOD with crack-free stitching and frustum culling
- **WHEN** `InfiniteOceanGeometry::BuildQuadtreeNodes`, `BuildOctreeNodes`, or `GeneratePatchForView` runs with a camera position and `viewProj` matrix
- **THEN** adjacent kept leaves differ by at most 1 depth level, `edgeStitchMask` is computed prior to frustum culling, boundary vertices bordering coarser neighbors collapse onto shared even vertices, and nodes outside the `[0, w]` clip frustum (padded by `verticalBoundsPadding`) are culled

### Requirement: Abstract water body types, transform tracking, deterministic sync, physics, and integration
Water SHALL separate `OceanWaterBody`, `RiverWaterBody`, `LakeWaterBody`, and `WaterfallWaterBody` behind `IWaterBody` / `IWaterBodySurface`, provide `WaterPhysics` (`EvaluateWaterSubmersion` and multi-pontoon `EvaluateBuoyancy`), `WaterIntegration` (`EvaluateSwimming`, `EvaluateSurfaceDrifters`, `WaterWeatherBinding`), `SYNC_WAVE_CLOCK` deterministic clock synchronization, and transactional `ExportSyncState` / `ApplySyncState` (`WaterSessionSyncState`, including late-arriving disturbance reconstruction). `RiverWaterBody` and `WaterfallWaterBody` SHALL evaluate local-space bounds and transform surface samples and normals via `modelMatrix` / `invModelMatrix` while emitting local-space geometry plus `draw.modelMatrix` (resetting `draw.gerstner.waveCount = 0` when no Gerstner wave field is present). All four typed World components (`OceanWaterComponent`, `LakeWaterComponent`, `RiverWaterComponent`, `WaterfallWaterComponent`) SHALL implement `ITransformEvent` and fold actor transform updates into `GetConfigRevision()`.

#### Scenario: Synchronized client-server Gerstner and WaveParticle reconstruction
- **WHEN** client `WaterSession` instances receive `ExportSyncState` / `ApplySyncState` (or `SYNC_WAVE_CLOCK`) from a server session, including a delayed `APPLY_WAVE_DISTURBANCE` carrying `spawnWavePhaseSeconds`
- **THEN** matched bodies validate transactionally before mutation and equal future simulation steps yield matching surface height and normal values

#### Scenario: Transformed water body components update simulation and render state
- **WHEN** an Actor carrying `OceanWaterComponent` (finite bounds), `LakeWaterComponent`, `RiverWaterComponent`, or `WaterfallWaterComponent` is translated, rotated, or scaled during simulation
- **THEN** `GetConfigRevision()` changes via `ITransformEvent` + `HashActorTransform`, the next `WaterSystem::PreTick` refreshes `WaterSession`, `Ocean`/`Lake` update world bounds, and `River`/`Waterfall` update `modelMatrix` and world-space sampling

### Requirement: Compute FFT, TBDR optical rendering, asset pipelines, codecs, metadata, editor debug actions, and shader cook inventory
Water SHALL render using a 3-cascade 256×256 JONSWAP Compute FFT (persistent `H0` atlas, `WaterFftHorizontal.slang` `CSInitSpectrum`/`CSMain`, `WaterFftVertical.slang`, `WaterFftMip.slang`), conservative 5-mip Hi-Z pyramid (`WaterHiZ.slang`), GPU compute meshlet culling (`WaterMeshletCull.slang`), capped half-res `"water.scene.copy"`, and dual-mode `AURORA_TILE_LOCAL_READ` TBDR `FrameSubpassChain` (`"water.depth"` → `"water.surface"` → optional `"water.tsaa.reactive"`) with pre-baked 256×256 Voronoi/FBM detail mip chain (foam + caustics), Beer-Lambert refraction, sun-aligned SSS, 2-step jittered SSR, GGX specular, underwater Snell's window/TIR shading, and all 11 `WaterDebugView` modes (`NONE`..`FFT_CASCADES`, `END = 12`) in `Water.Render.Static` (`WaterPayload` v4). Water SHALL provide type-tagged `SaveWaterBody`/`LoadWaterBody` codecs (`VERSION = 3`) in `Water.Assets.Static`, register metadata in `Water.Metadata` (marking custom meshes with `"AuroraMesh"`, flow maps with `"AuroraTexture"`, and `WaterDebugView` through `END`), expose `WaterSurfaceDrifterComponent` evaluated via `WaterDrifterRegistry`, resolve `AuroraMesh` (`U16`/`U32`) and `AuroraTexture` flow maps across `LOADING`/`LOADED`/`FAILED` states with active-`deviceEpoch` `releasedResources` in `WaterRenderSource`, register non-mutating `View -> Water Debug` actions via `Water.Editor` (`WaterDebugViewOverride` + `SKY_WATER_DEBUG_VIEW`), and list all runtime shader entries and boolean variants in `engine/water/resources.json`.

#### Scenario: Optical multi-pass water depth and surface composition with flow-map fallback and debug views
- **WHEN** `WaterRenderFeature::Build` executes with valid water draws and scene depth (with or without bound flow-map images)
- **THEN** it runs Compute FFT for ocean bodies (skipping FFT passes for non-ocean frames), conditionally runs capped half-res `"water.scene.copy"` when `stage.color` is `SAMPLED` and `debugView == NONE`, executes TBDR `"water.depth"` → `"water.surface"` (plus `"water.tsaa.reactive"` when temporal response is active) with a 1×1 neutral fallback flow map when unbound, and supports all 11 `WaterDebugView` modes via `WATER_DEBUG_VIEW` variant specialization

#### Scenario: Offline shader cook inventory covers all runtime entries and variants
- **WHEN** `python/shader_headers.py` and `python/shader_project.py` parse `engine/water/resources.json` for `vulkan`, `metal`, and `d3d12`
- **THEN** all shader entries (including `CSInitSpectrum` and `VSReactive`) and boolean variants (`WATER_DEBUG_VIEW`, `AURORA_TILE_LOCAL_READ`) validate and emit requests with zero errors

