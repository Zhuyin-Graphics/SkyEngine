---
title: "Water System Design"
description: "SkyEngine Water subsystem ownership, decoupled wave simulators, deterministic sync, quadtree/octree ocean LOD with compute meshlet culling, 3-cascade JONSWAP Compute FFT, TBDR subpass rendering, River/Waterfall AuroraMesh and AuroraTexture pipelines, Water.Editor debug controls, and delivery status."
module: "water"
updated: "2026-12-22"
---

## Scope and Ownership

Water is an engine-owned subsystem under `engine/water` (mirroring `engine/weather`), with no plugin registration (`plugins/water` is not created). Pure CPU wave simulation, surface geometry generation, water-body abstractions, buoyancy/submersion physics, gameplay swimming/drifter contracts, deterministic sync payloads, and render-frame construction depend only on `Core`.

| Directory / Target | Responsibility and Dependencies |
|---|---|
| `core` / `Water.Interface` | Decoupled wave simulators (`IWaterWaveSimulator`, `GerstnerWaveSimulator`, `WaveParticleSimulator`, `CompositeWaveSimulator`), decoupled geometry (`IWaterGeometry`, `InfiniteOceanGeometry`, `SimpleMeshGeometry`, `CustomMeshGeometry`), abstract water bodies (`IWaterBody`, `OceanWaterBody`, `RiverWaterBody`, `LakeWaterBody`, `WaterfallWaterBody`), immutable `WaterSnapshot`, `WaterSync.h` contracts (`WaterSessionSyncState`, `WaveParticleSyncState`, `WaterClockSyncPayload`), `WaterDebugView` (`END = 12`) + `WaterDebugViewOverride` (`Singleton<T>`), physics/integration contracts, and `IWaterSession`/`IWaterWorldProvider`; links only `Core` |
| `core` / `Water` | Concrete `WaterSession` simulation host (`host/include/water/WaterSession.h`) orchestrating global clock/transitions, `SYNC_WAVE_CLOCK`, `ExportSyncState`/`ApplySyncState`, `APPLY_WAVE_DISTURBANCE` routing, and stateful `IWaterBody` synchronization with zero `WaveParticle` coupling; links only `Water.Interface` |
| `assets` / `Water.Assets.Static`, `Water.Metadata` | Versioned binary codecs (`VERSION = 3`: `Save/LoadWaterPreset`, polymorphic `Save/LoadWaterBody`, `Save/LoadWaterCheckpoint`) and sole shared metadata owner (`RegisterWaterMetadata`); links `Water.Interface` and `Framework` |
| `render` / `Water.Render.Static` | `WaterRenderFeature` (`aurora::ISceneRenderExtension`, order `75`, `BuiltinRenderFeatureIndex::WATER = 11`): 3-cascade 256×256 JONSWAP Compute FFT with persistent `H0` spectrum atlas (`WaterFftHorizontal.slang` `CSInitSpectrum`/`CSMain`, `WaterFftVertical.slang`, `WaterFftMip.slang`), conservative 5-mip Hi-Z pyramid (`WaterHiZ.slang`), GPU compute meshlet frustum + Hi-Z occlusion culling and indirect draws (`WaterMeshletCull.slang`), capped half-res `"water.scene.copy"`, TBDR `FrameSubpassChain` with dual-mode `AURORA_TILE_LOCAL_READ` (`"water.depth"` → `"water.surface"` → optional `"water.tsaa.reactive"`), pre-baked 256×256 Voronoi/FBM detail mip chain (foam + caustics), and variable-length binary `WaterPayload` (`VERSION = 4`); links `Water.Interface` and `Aurora.Core.Static` |
| `adaptor` / `Water.Adaptor.Static`, `Water.World` | `WaterSystem` (`IWorldSubSystem::PreTick`, `OnWorldReset`), typed World components (`OceanWaterComponent`, `RiverWaterComponent`, `LakeWaterComponent`, `WaterfallWaterComponent` with `ITransformEvent` transform revision tracking on all four, plus `WaterSurfaceDrifterComponent`), `WaterBodyRegistry` (`Singleton<T>`), `WaterDrifterRegistry` (`Singleton<T>`), `WaterWorldProvider` (`Singleton<T>`), and sole component metadata owner (`ReflectWaterBodyComponents`); public dependencies `Water.Interface` and `Framework`, private `Water` and `Weather.Interface` |
| `adaptor/render` / `Water.RenderAdaptor.Static`, `Water.Render` | `WaterFrameEvaluator` (applying `WaterDebugViewOverride` to authored and live frames), `WaterRenderSource` (`BuiltinRenderFeatureIndex::WATER = 11`), `AuroraMesh` + `AuroraTexture` asset resolution, same-epoch `releasedResources` lifecycle, and `SceneExtensionRetirementQueue` retirement; links `Water.Render.Static`, `Framework`, `Aurora.Adaptor.Static`, and `Weather.Interface` |
| `editor` / `Water.Editor.Static`, `Water.Editor` | `WaterEditorService` registering `View -> Water Debug` submenu actions (Auto, all `WaterDebugView` modes, Cycle) via `EditorActionRegistry` and `SKY_WATER_DEBUG_VIEW` env override, driving `WaterDebugViewOverride`; gated by `SKY_BUILD_WATER AND SKY_BUILD_SANDBOX`; links `Water.Interface`, `EditorCore`, and `Framework` |

`SKY_BUILD_WATER` gates `assets`, `render`, `adaptor`, and `adaptor/render` across `engine/water/CMakeLists.txt` and module manifests (`configs/modules_editor.json`, `configs/modules_game.json`, `configs/modules_asset_tool.json`, `engine/templates/game/configs/modules_game.json`); `engine/water/editor` is gated by `SKY_BUILD_WATER AND SKY_BUILD_SANDBOX`. `Water.Interface` and `Water` remain buildable and testable when `SKY_BUILD_WATER=OFF`.

## Key Architectural Separations

### 1. Simulator vs. Geometry vs. Session Decoupling & Deterministic Sync

- **Wave Simulators (`IWaterWaveSimulator` / `IWaterWaveField`)**: `GerstnerWaveSimulator`, `WaveParticleSimulator`, and `CompositeWaveSimulator` operate purely on spatial/temporal wave physics (`Step`, `ApplyDisturbance`, `CaptureField`, `SampleWave`, `ExportGpuImpulses`, `ExtractGerstnerConfig`, `ExportSyncState`/`CanApplySyncState`/`ApplySyncState`) with zero knowledge of mesh topology, LODs, or World components.
  - `GerstnerWaveSimulator`: analytical Gerstner wave spectrum (`MAX_GERSTNER_WAVES = 4`) driven deterministically by `wavePhaseSeconds` (`ComputeWavePhaseSeconds` supporting `WaterCommandType::SYNC_WAVE_CLOCK`).
  - `WaveParticleSimulator`: stateful radial impulse propagation (`MAX_WAVE_PARTICLES = 64`), exponential damping, lifetime pruning, deterministic GPU impulse export (`MAX_GPU_WAVE_IMPULSES = 4` sorted by spawn phase and `particleId`), and full particle sync records.
  - `CompositeWaveSimulator`: additive composition of child `IWaterWaveSimulator`s (used when Ocean combines Gerstner waves and Wave Particles).
- **Surface Geometry (`IWaterGeometry`)**: `InfiniteOceanGeometry`, `SimpleMeshGeometry`, and `CustomMeshGeometry` generate `WaterMeshPatch` / `WaterGeometryRenderDesc` purely from bounds/camera/settings with zero wave simulation state.
- **`WaterSession` Isolation & Transactional Sync**: `WaterSession` contains zero `WaveParticle` headers, state, or implementation logic. It preserves existing `IWaterBody` instances (and their stateful wave simulators) across `SyncBodies` when `(id, revision)` matches, and routes `WaterCommandType::APPLY_WAVE_DISTURBANCE` through `IWaterBody::ApplyDisturbance`. `ExportSyncState` / `ApplySyncState` (`WaterSessionSyncState`) pre-validate all matched bodies before mutating session state, propagate `WaterWaveSyncCapability`, and support late-arriving `APPLY_WAVE_DISTURBANCE` reconstruction using `spawnWavePhaseSeconds`.

### 2. Quadtree/Octree Ocean LOD & GPU Soft-Meshlet Culling

`InfiniteOceanGeometry` (`WaterGeometryType::INFINITE_OCEAN_MESH`) implements CPU-side camera-driven LOD with `InfiniteOceanMeshSettings` (`worldExtent`, `lodLevels`, `patchSubdivisions` even `[2, 64]`, `lodSplitRatio`, `followCameraXZ`):

- **Snapped Root & 2:1 Balance**: `BuildQuadtreeNodes` snaps the root center to leaf-cell grid increments around `cameraPos.xz`, splits based on 3D distance, and balances adjacent leaves to at most one depth difference.
- **Post-Balance `[0, w]` Frustum Culling & Edge Stitching**: Leaf `edgeStitchMask` (coarser neighbors, bits `0..3`) and `finerNeighborMask` (finer neighbors, bits `4..7`) are computed before culling. Clip planes follow Aurora's `[0, w]` convention against displacement-aware AABBs. `GeneratePatch` / `GeneratePatchForView` collapse odd boundary vertices along stitched edges; `WaterRenderFeature` additionally applies continuous vertex morphing in `WaterDepth.slang`.
- **Compute Soft-Meshlet Pipeline**: `WaterRenderFeature` caches `BuildOctreeNodes` seeds across frames when camera/viewProj/settings match, uploads seeds to a persistent GPU buffer (`oceanSeedGpu`), builds a conservative 5-mip Hi-Z pyramid (`WaterHiZ.slang`: `CSBuildBase` with `GatherRed` + `CSMipChain`), runs `WaterMeshletCull.slang` (`CSInit` + `CSMain` 6-plane frustum + Hi-Z occlusion culling + optional FFT height bound expansion), and draws the unit grid via `DrawIndexedIndirect`. Contexts without transient GPU storage buffers fall back to CPU soft-meshlet expansion.

### 3. Abstract Water Body Types & Transform Tracking Contract

`IWaterBody` / `IWaterBodySurface` separate type-specific behavior, priority, surface sampling, and render draw construction across four concrete bodies:

| Body Type | Priority | Default Simulator / Geometry | Transform & Bounds Space |
|---|---|---|---|
| `OceanWaterBody` | `0` | `GerstnerWaveSimulator` / `InfiniteOceanGeometry` | World-space bounds offset by Actor translation; `modelMatrix = Identity()` |
| `LakeWaterBody` | `10` | `WaveParticleSimulator` / `SimpleMeshGeometry` | World-space bounds offset by Actor translation; `modelMatrix = Identity()` |
| `RiverWaterBody` | `20` | `WaveParticleSimulator` / `SimpleMeshGeometry` or `CustomMeshGeometry` | Local-space `boundsMin`/`boundsMax`; carries `modelMatrix` |
| `WaterfallWaterBody` | `30` | `WaveParticleSimulator` / `SimpleMeshGeometry` or `CustomMeshGeometry` | Local-space `boundsMin`/`boundsMax`; carries `modelMatrix` |

- `RiverWaterSurface` and `WaterfallWaterSurface` store `modelMatrix` and precomputed `invModelMatrix` (validated finite and invertible). `ContainsXZ` and `SampleSurface` transform world positions into local space, evaluate local bounds/waves/flow, and transform outputs and normals (`invModelMatrix^T` upper 3×3 normalized) back to world space.
- `BuildRenderDraw` leaves `draw.geometry` in local space for River/Waterfall, populates `draw.modelMatrix`, `customMeshAsset`, `flowMapAsset`, `flowMapStrength`, `flowUvScale`, and the five GPU procedural parameter packs, and resets `draw.gerstner.waveCount = 0` when no Gerstner field is present.
- In `Water.Adaptor.Static`, all four typed components (`OceanWaterComponent`, `LakeWaterComponent`, `RiverWaterComponent`, `WaterfallWaterComponent`) implement `ITransformEvent` (bound in `TryAttachToWorld`, unbound in `OnDetachFromWorld`) and fold `Actor`'s `TransformComponent::GetWorldTransform()` hash + `transformRevision` into `GetConfigRevision()` via `HashActorTransform` so Actor moves/rotations/scales trigger `WaterSession::SyncBodies`. `WaterSurfaceDrifterComponent` registers with `WaterDrifterRegistry` (`Singleton<T>`), and `WaterSystem::PreTick` evaluates active drifters via `EvaluateSurfaceDrifters`.

### 4. Custom Mesh (`AuroraMesh`) & Pre-Baked Flow Map (`AuroraTexture`) Pipeline

- **Metadata & Asset References**: `Water.Metadata` annotates `CustomMeshSettings::meshAsset`, `RiverBodyParams::customMeshAsset`, and `WaterfallBodyParams::customMeshAsset` with `ASSET_TYPE = "AuroraMesh"`, and `RiverBodyParams::flowMapAsset` / `WaterfallBodyParams::flowMapAsset` with `"AuroraTexture"`. `RiverWaterComponent` and `WaterfallWaterComponent` expose matching `CollectAssetReferences` and `PersistentDataType` asset collectors.
- **Render Extraction (`WaterRenderSource`)**: Loads `Asset<aurora::Mesh>` (`POSITION` `F_RGB32` required, `NORMAL`/`UV1` optional, `U16` widened to `uint32_t` or `U32` with bounds checks) with `(revision, instanceId)` cache keys, leaving `customMesh = nullptr` while `LOADING` for fallback geometry. Resolves `flowMapAsset` via `ISceneResourceSource::ResolveImage` (or `AssetManager` + `ConvertSceneImage` fallback), emits `ResourceCpuReady` for newly published keys, and only emits `releasedResources` for active `deviceEpoch` keys (cleared on `newSession` and `RequestRetire()`).
- **Wire Encoding (`WaterPayload` v4)**: `EncodeWaterFrame` preserves the 2-argument overload and adds the 3-argument `std::span<const WaterEncodedDrawExtras>` overload encoding `WaterPayload` (`VERSION = 4`, up to `16 MiB`) with overflow-safe bounds checks in `DecodeWaterPayload`.

### 5. Multi-Pass Optical Aurora Rendering & Compute FFT

`WaterRenderFeature` (`GetName() = "water.surface"`, `GetOrder() = 75`, `BuiltinRenderFeatureIndex::WATER = 11`) executes the following pipeline per frame when ocean/water draws are present:

1. **3-Cascade 256×256 JONSWAP Compute FFT (Ocean only)**:
   - Persistent `768×256 RGBA32_SFLOAT` `H0` spectrum atlas populated by `WaterFftHorizontal.slang:CSInitSpectrum` (cached by wind/fetch/amplitude key `FftH0CacheKey`).
   - Three fixed cascades (`389 m`, `79 m` rotated `+29°`, `13.7 m` rotated `-41°`) evolved via batched `water.fft.horiz` (`WaterFftHorizontal.slang:CSMain`) and `water.fft.vert` (`WaterFftVertical.slang:CSMain`), producing displacement and Jacobian/slope derivative images.
   - Single-pass hierarchical derivative mipmap generation (`water.fft.mip`, `WaterFftMip.slang:CSMain`, 5 mips) feeding distance-gated LEAN roughness. Non-ocean frames skip FFT compute passes and bind a persistent `1×1` fallback.
2. **Hi-Z Pyramid & Compute Soft-Meshlet Culling (Ocean)**:
   - `water.hiz.base` / `water.hiz.mip` (`WaterHiZ.slang`) build a 5-mip conservative furthest-depth pyramid (`R32_SFLOAT`) from `stage.depth`.
   - `water.meshlet.init` / `water.meshlet.cull` (`WaterMeshletCull.slang`) perform 6-plane frustum + Hi-Z occlusion culling and emit compact `WaterPatchInstance` buffers + `CmdDrawIndexed` indirect args.
3. **Capped Half-Resolution Scene Copy (`"water.scene.copy"`)**:
   - When `stage.color` supports `SAMPLED` and `debugView == NONE`, renders a half-resolution `RGBA16_SFLOAT` copy (capped at `1280×720`) with scene depth for refraction and SSR.
4. **TBDR Subpass Chain (`FrameSubpassChain`, `AURORA_TILE_LOCAL_READ` dual-mode)**:
   - **Subpass 0 (`"water.depth"`, `WaterDepth.slang`)**: Renders water geometry into transient `D32` depth + 3 tile G-buffer targets (`waterSurfaceDataImage` `RGBA16_SFLOAT`, `waterBodyAuxImage` `RGBA8_UNORM`, `waterClipDepthImage` `R32_SFLOAT`). Samples the 3-cascade FFT textures (or Gerstner waves for non-FFT bodies), wave particles, procedural wavelets/breaking/whirlpool/lake ripples/waterfall drops, dual-phase flow maps, and a pre-baked `256×256` tileable Voronoi/FBM detail mip chain (`rg = slope`, `b = lacy foam`, `a = caustic`). Uses `WATER_DEBUG_VIEW` specialization.
   - **Subpass 1 (`"water.surface"`, `WaterSurface.slang`)**: Reads tile G-buffer inputs via `SubpassInput` (`AURORA_TILE_LOCAL_READ=1`) or `Texture2D.Load` (`AURORA_TILE_LOCAL_READ=0`). Composites per-body Beer-Lambert refraction with background depth validation, projected caustics, sun-aligned SSS, analytical sky + 2-step jittered SSR (within `42 m`), GGX sun specular, lit crest/shoreline/rapids/cascade foam, waterfall mist, underwater Snell's window/TIR shading, aerial fog, and hardware blending onto `stage.color`.
   - **Subpass 2 (`"water.tsaa.reactive"`, `WaterSurface.slang:VSReactive`/`FSReactive`)**: Writes reactive mask onto `stage.temporalResponse` when TSAA is active.
5. **Diagnostic Debug Views (`WaterDebugView`, `END = 12`)**:
   - Supports `NONE`, `WATER_DEPTH`, `SURFACE_NORMAL`, `FLOW_VELOCITY`, `FOAM_MASK`, `QUADTREE_LOD`, `WIREFRAME`, `OCTREE_SPATIAL`, `WAVE_VELOCITY`, `WAVE_ENERGY`, `WAVE_PARTICLES`, and `FFT_CASCADES` (`WATER_DEBUG_VIEW` bool variant).
6. **Offline Shader Cook Inventory (`engine/water/resources.json`)**:
   - Declares all runtime shader entries (including `CSInitSpectrum` and `VSReactive`) and boolean variants (`WATER_DEBUG_VIEW` for `WaterDepth.slang`, `AURORA_TILE_LOCAL_READ × WATER_DEBUG_VIEW` for `WaterSurface.slang`).

### 6. Physics, Gameplay Integration, Editor & Cross-DLL Ownership

- **Physics (`WaterPhysics.h`)**: Pure `EvaluateWaterSubmersion` and multi-pontoon `EvaluateBuoyancy` contracts over immutable `WaterSnapshot`.
- **Integration (`WaterIntegration.h`)**: Pure `EvaluateSwimming` (`SwimmingPhase { OUT_OF_WATER, WADING, SURFACE_SWIMMING, DIVING, END }`), `EvaluateSurfaceDrifters` (driven live by `WaterSurfaceDrifterComponent` + `WaterSystem::PreTick`), and `WaterWeatherBinding`.
- **Editor (`Water.Editor`)**: Registers `View -> Water Debug` checkable actions and cycle command through `EditorActionRegistry` and `EditorExtensionRegistry`, reading optional `SKY_WATER_DEBUG_VIEW` env override at registration time and driving `WaterDebugViewOverride` without mutating component state.
- **Cross-DLL Contracts**: `WaterBodyRegistry`, `WaterDrifterRegistry`, `WaterWorldProvider`, and `WaterDebugViewOverride` inherit `sky::Singleton<T>`. `Water.Metadata` is the sole reflection owner for `Water.Interface` types (`RegisterWaterMetadata`), and `Water.World` is the sole reflection owner for World components (`ReflectWaterBodyComponents`). All enums define `END` as exclusive upper bound, and no `throw` / `try` / `catch` or `dynamic_cast` is used.

## Delivery Status & Follow-Up

| Phase | Scope | Status |
|---|---|---|
| Phase 1: Foundation, Advanced GPU Pipeline & Editor Debug Closure | Decoupled wave simulators & geometries, `WaterSession` isolation & deterministic `WaterSessionSyncState` sync, quadtree/octree ocean LOD + Hi-Z + GPU compute meshlet culling/indirect draw, 3-cascade 256×256 JONSWAP Compute FFT with persistent `H0` cache, capped half-res `water.scene.copy`, TBDR `FrameSubpassChain` with `AURORA_TILE_LOCAL_READ` (`water.depth` → `water.surface` → `water.tsaa.reactive`), 256×256 Voronoi/FBM detail mip chain (foam + caustics), 2-step jittered SSR, underwater Snell's window/TIR, 11 `WaterDebugView` modes (`END = 12`), `WaterArchive` v3 & `Water.Metadata`, all 4 typed World components with `ITransformEvent` tracking + `WaterSurfaceDrifterComponent`, `WaterRenderSource` `AuroraMesh`/`AuroraTexture` pipelines & same-epoch `releasedResources`, `Water.Editor` debug menu, complete `engine/water/resources.json` cook inventory, `WaterAuthoringTest`, and `Water.NativeTest` (cross-backend Slang compile + live GPU tests) | Delivered |
| Phase 2: Gameplay/Physics Alignment & Visual Completeness | Authorable FFT spectrum settings in `OceanBodyParams` + CPU/GPU FFT sampling alignment, `Physics` rigid-body buoyancy bridge & wake disturbance emission, `Terrain` bed-height query integration, `WaterSessionSyncState` binary codec in `WaterArchive`, underwater fullscreen volume fog/waterline post-process, directional shadow sampling, scene IBL/skybox reflection & configurable SSR tiers | Planned |
| Phase 3: Authoring Tools & Ecosystem Effects | River spline → mesh/flowmap authoring & editor creation menus in `Water.Editor`, `Particle`/`Audio` hooks for mist/splashes/ambience, and optional 2D shallow-water heightfield simulation | Planned |
