## Why

SkyEngine needs an engine-owned water simulation and rendering foundation (`engine/water`) modeled after `engine/weather`, with clean separation between wave simulators, surface geometry (quadtree/octree ocean LOD with compute meshlet culling and custom meshes), abstract water body types with transform tracking, deterministic wave/particle sync, pre-baked flow-map and mesh asset pipelines (`AuroraTexture` / `AuroraMesh`), 3-cascade JONSWAP Compute FFT, TBDR multi-pass Aurora rendering, and editor debug-view controls.

## What Changes

- Add `engine/water/{core,assets,render,adaptor,adaptor/render,editor}` with `Water.Interface`, `Water`, `Water.Assets.Static`, `Water.Metadata`, `Water.Render.Static`, `Water.Adaptor.Static`, `Water.World`, `Water.RenderAdaptor.Static`, `Water.Render`, `Water.Editor.Static`, and `Water.Editor`.
- Decouple wave simulators (`IWaterWaveSimulator`, `GerstnerWaveSimulator`, `WaveParticleSimulator`, `CompositeWaveSimulator`) from surface geometry (`IWaterGeometry`, `InfiniteOceanGeometry` with 2:1-balanced quadtree/octree LOD + edge stitching + post-balance `[0, w]` frustum culling, `SimpleMeshGeometry`, and `CustomMeshGeometry` backed by `AuroraMesh`), keeping `WaterSession` free of `WaveParticle` implementation logic.
- Add deterministic multi-body sync contracts (`WaterSync.h`: `WaterSessionSyncState`, `WaveParticleSyncState`, `WaterClockSyncPayload`) and transactional `ExportSyncState` / `ApplySyncState` on `WaterSession` with late-arriving disturbance reconstruction.
- Abstract water body types via `IWaterBody` / `IWaterBodySurface` (`OceanWaterBody`, `RiverWaterBody`, `LakeWaterBody`, `WaterfallWaterBody`), typed World components (`OceanWaterComponent`, `RiverWaterComponent`, `LakeWaterComponent`, `WaterfallWaterComponent` all with `ITransformEvent` revision tracking, plus `WaterSurfaceDrifterComponent`), and polymorphic binary codecs (`WaterArchive` v3).
- Wire `AuroraMesh` custom meshes and `AuroraTexture` flow maps end-to-end across Core, `Water.Metadata`, World components, `WaterRenderSource` (with same-epoch `releasedResources` lifecycle), `WaterPayload` v4, and `WaterRenderFeature`.
- Implement Compute FFT + Hi-Z + Compute Meshlet culling + TBDR subpass optical rendering in `WaterRenderFeature`: persistent `H0` 3-cascade 256×256 JONSWAP FFT (`WaterFftHorizontal.slang`, `WaterFftVertical.slang`, `WaterFftMip.slang`), 5-mip conservative Hi-Z (`WaterHiZ.slang`), GPU frustum/Hi-Z meshlet culling with indirect draws (`WaterMeshletCull.slang`), capped half-res `"water.scene.copy"`, dual-mode `AURORA_TILE_LOCAL_READ` `FrameSubpassChain` (`"water.depth"` → `"water.surface"` → optional `"water.tsaa.reactive"`), pre-baked 256×256 Voronoi/FBM detail mip chain (foam + caustics), Beer-Lambert refraction, SSS, 2-step jittered SSR, GGX specular, underwater Snell's window/TIR, and 11 `WaterDebugView` modes (`END = 12`).
- Add `Water.Editor` (`WaterEditorService`, `View -> Water Debug` submenu via `EditorActionRegistry`, `SKY_WATER_DEBUG_VIEW` override) driving `WaterDebugViewOverride` (`Singleton<T>`), and complete `engine/water/resources.json` offline shader cook entries and boolean variants.
- Verify authoring workflows (`WaterAuthoringTest` in `EditorShellTest`), editor debug actions (`Water.EditorTest`), transform tracking (`Water.WorldTest`), offline shader inventory (`shader_headers.py` + `shader_project.py`), cross-backend Slang compilation + live GPU rendering (`Water.NativeTest`), and isolated `SKY_BUILD_WATER=OFF` builds.

## Capabilities

### New Capabilities

- `water`: Engine-owned decoupled wave simulators, deterministic wave/particle sync, quadtree/octree ocean LOD with compute meshlet culling and `AuroraMesh` custom-mesh surface geometries, polymorphic water body types with `ITransformEvent` tracking, buoyancy/swimming/drifter contracts, codecs, metadata, World integration, `AuroraTexture` flow-map resolution, 3-cascade Compute FFT, TBDR multi-pass Aurora rendering with 11 debug views, and `Water.Editor` debug controls.

## Impact

New `engine/water` targets, `SKY_BUILD_WATER` build option, `BuiltinRenderFeatureIndex::WATER` slot, module manifests (`modules_editor.json`, `modules_game.json`, `modules_asset_tool.json`, `engine/templates/game/configs/modules_game.json`), `engine/water/resources.json` shader exports/entries/variants (including `CSInitSpectrum`, `VSReactive`, `WATER_DEBUG_VIEW`, and `AURORA_TILE_LOCAL_READ`), `WaterAuthoringTest`, `Water.EditorTest`, `Water.NativeTest`, design documentation, and verification record. Commit and archive remain user-controlled.
