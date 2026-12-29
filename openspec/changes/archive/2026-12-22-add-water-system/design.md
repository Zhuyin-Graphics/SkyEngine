## Context

`engine/water` follows the established engine subsystem layout (`engine/weather`): CPU contracts, deterministic sync, and simulation host live under `engine/water/core`, serialization and reflection under `engine/water/assets`, Compute FFT / Hi-Z / Meshlet culling / TBDR Aurora render feature and Slang shaders under `engine/water/render`, World lifecycle and typed components under `engine/water/adaptor`, render extraction under `engine/water/adaptor/render`, and editor debug menu actions under `engine/water/editor`.

## Goals / Non-Goals

**Goals:**
- Cleanly decouple `IWaterWaveSimulator` (`GerstnerWaveSimulator`, `WaveParticleSimulator`, `CompositeWaveSimulator`) from `IWaterGeometry` (`InfiniteOceanGeometry`, `SimpleMeshGeometry`, `CustomMeshGeometry`), keeping `WaterSession` completely free of `WaveParticle` headers, state, or logic.
- Support deterministic peer synchronization via `WaterSync.h` (`WaterSessionSyncState`, `WaveParticleSyncState`, `WaterClockSyncPayload`) and transactional `WaterSession::ExportSyncState` / `ApplySyncState` including late-arriving disturbance reconstruction.
- Implement 2:1-balanced quadtree/octree LOD in `InfiniteOceanGeometry` with snapped camera-following root, 3D distance splitting, `edgeStitchMask`/`finerNeighborMask` boundary stitching, and post-balance `[0, w]` frustum culling using displacement-aware `verticalBoundsPadding`, feeding GPU Compute Soft-Meshlet culling (`WaterMeshletCull.slang`) and `DrawIndexedIndirect`.
- Abstract `OceanWaterBody`, `RiverWaterBody`, `LakeWaterBody`, and `WaterfallWaterBody` behind `IWaterBody` / `IWaterBodySurface`, supporting local-space bounds + `modelMatrix` transforms on `River` and `Waterfall`, world-offset bounds on `Ocean` and `Lake`, `ITransformEvent` revision tracking on all four World components, `WaterSurfaceDrifterComponent` evaluated via `WaterDrifterRegistry` in `WaterSystem::PreTick`, and polymorphic `SaveWaterBody` / `LoadWaterBody` codecs (`VERSION = 3`).
- Reuse SkyEngine's `AuroraMesh` (`Asset<aurora::Mesh>`) and `AuroraTexture` (`Asset<aurora::Texture>` / `ISceneResourceSource::ResolveImage` / `ConvertSceneImage`) end-to-end for `River` and `Waterfall`, including `LOADING`/`FAILED` handling and same-epoch `releasedResources` lifecycle in `WaterRenderSource`.
- Implement 3-cascade 256×256 JONSWAP Compute FFT (`WaterFftHorizontal.slang` `CSInitSpectrum`/`CSMain`, `WaterFftVertical.slang`, `WaterFftMip.slang` with persistent `H0` atlas), conservative 5-mip Hi-Z pyramid (`WaterHiZ.slang`), capped half-res `"water.scene.copy"`, and TBDR `FrameSubpassChain` with dual-mode `AURORA_TILE_LOCAL_READ` (`"water.depth"` → `"water.surface"` → optional `"water.tsaa.reactive"`), pre-baked 256×256 Voronoi/FBM detail mip chain (foam + caustics), 2-step jittered SSR, underwater Snell's window/TIR shading, and all 11 `WaterDebugView` modes (`END = 12`).
- Expose non-mutating debug-view switching via `WaterDebugViewOverride` (`Singleton<T>`) and `Water.Editor` (`View -> Water Debug` submenu + `SKY_WATER_DEBUG_VIEW`), and keep `engine/water/resources.json` complete for offline shader cooking.
- Support `SKY_BUILD_WATER=OFF` for headless CPU-only builds (`Water.Interface` and `Water`) without failing compilation or tests.

**Non-Goals (Deferred to Phase 2/3):**
- Exposing FFT cascade/spectrum parameters in `OceanBodyParams` and aligning CPU wave sampling with GPU Compute FFT.
- Wiring `EvaluateBuoyancy` / `EvaluateSwimming` into `Physics` rigid-body stepping or character controllers, querying `Terrain` bed elevation, or connecting `Particle`/`Audio` splash and mist hooks.
- Fullscreen underwater volume fog/waterline post-processing, directional shadow sampling, scene IBL/skybox environment reflections, and configurable SSR quality tiers.
- River spline authoring/flow-map baking tools, `WaterSessionSyncState` binary codec in `WaterArchive`, and 2D shallow-water heightfield simulation.

## Decisions

- `Water.Interface` links only `Core`; `Water` links `Water.Interface`; `Water.Assets.Static` links `Water.Interface` + `Framework` and `Water.Metadata` is its sole shared metadata definition owner (`RegisterWaterMetadata`).
- `WaterSession` preserves existing `IWaterBody` instances (and their stateful wave simulators) across `SyncBodies` when `(id, revision)` matches, forwards `WaterCommandType::APPLY_WAVE_DISTURBANCE` to `IWaterBody::ApplyDisturbance`, and validates all matched bodies before mutating live state in `ApplySyncState`.
- `WaterBodyRegistry`, `WaterDrifterRegistry`, `WaterWorldProvider`, and `WaterDebugViewOverride` inherit `sky::Singleton<T>`. `Water.World` (`ReflectWaterBodyComponents`) is the sole metadata owner for World components and registers `PersistentDataType` asset collectors for `"AuroraMesh"` and `"AuroraTexture"`. All four body components implement `ITransformEvent` and fold transform changes into `GetConfigRevision()` via `HashActorTransform`.
- `Water.Render.Static` preserves `EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId)` compatibility and adds `EncodeWaterFrame(..., std::span<const WaterEncodedDrawExtras>)` encoding `WaterPayload` (`VERSION = 4`) up to `16 MiB`; `WaterRenderFeature` compiles all FFT/Hi-Z/Meshlet/SceneCopy/Depth/Surface/Reactive shaders (specializing `AURORA_TILE_LOCAL_READ` and `WATER_DEBUG_VIEW` boolean variants) and runs at `BuiltinRenderFeatureIndex::WATER = 11` (`GetOrder() = 75`).
- `Water.Editor` is gated by `SKY_BUILD_WATER AND SKY_BUILD_SANDBOX`, links `Water.Interface`, `EditorCore`, and `Framework`, and registers actions solely through `EditorActionRegistry` / `EditorExtensionRegistry`.
- `engine/water/resources.json` explicitly lists all runtime shader entries (`CSInitSpectrum`, `VSReactive`, etc.) and JSON-boolean variant combinations matching `WaterDepth.slang.json`, `WaterSurface.slang.json`, and `WaterRenderFeature.cpp`.
- `WaterRenderSource` resolves `AuroraMesh` (`U16`/`U32`) and `AuroraTexture` flow maps across `LOADING`/`LOADED`/`FAILED` states and clears `publishedResources` on `newSession` / `RequestRetire()` so `releasedResources` only reports keys from the active `deviceEpoch`.

## Migration Plan

Initialize `engine/water` targets and module manifests without modifying unrelated subsystems. Commit and OpenSpec archive await explicit user confirmation.
