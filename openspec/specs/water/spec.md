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

### Requirement: Authorable Ocean FFT settings and CPU/GPU JONSWAP spectrum alignment
`Water.Interface` SHALL define trivially copyable `OceanFftSettings`, `ValidateOceanFftSettings`, `OceanFftResolvedParams`, `ResolveOceanFftRuntimeParams`, `EstimateJonswapRms`, `OceanFftH0Table`, and `OceanFftCpuField` depending only on `Core`. Default `OceanFftSettings` values SHALL reproduce the Phase 1 3-cascade JONSWAP parameters (`389 m`, `79 m`, `13.7 m`, `fetch = 80000 m`, `foamScale = 2.8`). `OceanWaterBody`, `WaterRenderBodyDraw` (`WaterPayload` v5), `WaterBodySyncState`, and `Water.Metadata` SHALL carry and validate `OceanFftSettings`. `WaterRenderFeature` SHALL drive Compute FFT passes directly from `ResolveOceanFftRuntimeParams` and skip FFT passes (binding the fallback image) when `fft.enabled` is false. `OceanWaterSurface::SampleSurface` SHALL evaluate the cached CPU 64×64 2D IFFT field (matching GPU `FFT_N = 256` Nyquist cutoff, cascade rotations, repeat-wrap bilinear sampling, and 1 Eulerian fixed-point correction step) while composing non-Gerstner wave fields (`WaveParticle`) via `IWaterWaveField::SampleNonGerstnerWave`, and SHALL fall back to analytical Gerstner when FFT is disabled.

#### Scenario: CPU FFT ocean sampling matches GPU heightmap and respects custom settings
- **WHEN** `OceanWaterBody` is configured with default or custom `OceanFftSettings` and rendered on the GPU
- **THEN** `OceanWaterSurface::SampleSurface` height closely matches the GPU heightmap across multiple timestamps, custom `amplitudeScale` and `cascadeLengths` alter both CPU and GPU surfaces, and `fft.enabled = false` falls back to analytical Gerstner while skipping FFT compute passes

#### Scenario: WaveParticle impulses compose with FFT ocean sampling
- **WHEN** an `OceanWaterBody` with `fft.enabled = true` uses a `CompositeWaveSimulator` combining `GerstnerWaveSimulator` and `WaveParticleSimulator`
- **THEN** `SampleSurface` adds the `WaveParticle` disturbance on top of the FFT surface without double-counting Gerstner waves

### Requirement: Transactional binary codec for WaterSessionSyncState and Archive v4
`Water.Assets.Static` (`WaterArchive` v4) SHALL serialize `OceanBodyParams::fft` inside `SaveWaterBody`/`LoadWaterBody` and `SaveWaterCheckpoint`/`LoadWaterCheckpoint`, and SHALL provide `SaveWaterSyncState` / `LoadWaterSyncState` (`SYNC_MAGIC`) for `WaterSessionSyncState` including clock payload, global transition state, optional `externalWind`, capability flags, body sync records, optional `oceanFft`, and recursive simulator sync states. Decoding SHALL validate magic, version, bool bytes, enum ranges against `END`, array/depth bounds, and `ValidateWaterSessionSyncState`, rejecting invalid or legacy payloads without mutating the destination object.

#### Scenario: Multi-body sync state binary round-trip and corruption rejection
- **WHEN** a `WaterSessionSyncState` containing custom `oceanFft`, `WaveParticle` records, and `externalWind` is serialized via `SaveWaterSyncState` and decoded via `LoadWaterSyncState`
- **THEN** all fields round-trip accurately, while truncated, version-mismatched, bad-bool, or out-of-range enum payloads fail explicitly and leave the destination `out` unchanged

### Requirement: Water Physics Buoyancy and Wake Integration
The Water subsystem SHALL evaluate per-pontoon buoyancy forces, hydrodynamic drag, and wake disturbance emission against immutable `WaterSnapshot` instances and bridge them cleanly to the World's `IPhysicsSystem` without depending on concrete physics backend plugins.

#### Scenario: Detailed pontoon force evaluation conserves clamped net force
- **WHEN** `EvaluateBuoyancyDetailed` evaluates a rigid body with one or more pontoons
- **THEN** the sum of reported per-pontoon forces equals `out.netForce` (including when `maxAcceleration` clamping is applied), and mismatched non-empty `outPontoonForces` buffers are rejected with `INVALID_ARGUMENT`.

#### Scenario: Wake disturbance emission respects speed thresholds, splash entry, and cooldown
- **WHEN** `EvaluateWakeDisturbance` evaluates a submerged body moving relative to water or entering the surface downward
- **THEN** no disturbance is emitted below `minRelativeSpeed`, splash entry or sustained motion after cooldown emits a validated `WaveDisturbance` clamped to `maxAmplitude`, and cooldown prevents emission spam.

#### Scenario: Physics step bridge drives dynamic rigid bodies and emits wakes safely
- **WHEN** a `World` runs with `WaterSystem`, `IPhysicsSystem`, and an enabled `WaterBuoyancyComponent` resolved via explicit binding or `IWaterPhysicsBodyResolver`
- **THEN** `BeforePhysicsStep` wakes submerged dynamic bodies, applies per-pontoon forces and angular drag decay, enqueues wake disturbances into `WaterSession`, and never halts physics stepping on non-fatal water queue errors.

### Requirement: Water Terrain Bed-Height Integration
The Water subsystem SHALL support optional terrain bed-height queries via `IWaterBedHeightProvider` retained on `WaterSnapshot`, with safe detachment and plugin-side provider bridges.

#### Scenario: Bed height overrides water depth, exposes dry land, and clamps submersion
- **WHEN** a `WaterSnapshot` carries an `IWaterBedHeightProvider` and `SampleSurface` hits a non-waterfall body
- **THEN** a finite bed height below `surfaceHeight` replaces `waterDepth` with `surfaceHeight - bedHeight`, a finite bed height at or above `surfaceHeight` reports `waterDepth = 0` and `insideWaterBody = false`, failed queries preserve authored depth, and `EvaluateWaterSubmersion` clamps `immersionDepth` to positive `sample.waterDepth`.

#### Scenario: Provider detachment keeps retained snapshots safe
- **WHEN** `TerrainWaterBridge::Teardown()` detaches its `TerrainWaterBedProvider` and the underlying `ITerrainSystem` is destroyed
- **THEN** queries through previously retained `WaterSnapshot` instances do not dereference the destroyed terrain system and cleanly fall back to authored water depth.

