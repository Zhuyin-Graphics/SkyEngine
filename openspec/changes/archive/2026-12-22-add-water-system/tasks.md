## 1. Build options and manifests

- [x] 1.1 Add `SKY_BUILD_WATER` build option, `BuiltinRenderFeatureIndex::WATER`, and module manifest entries (`modules_editor.json`, `modules_game.json`, `modules_asset_tool.json`, `engine/templates/game/configs/modules_game.json`).

## 2. Core refactor: Decoupled simulators, sync, ocean LOD, custom mesh, and transforms

- [x] 2.1 Implement separate `GerstnerWaveSimulator`, `WaveParticleSimulator`, `CompositeWaveSimulator`, and `IWaterGeometry` implementations (`InfiniteOceanGeometry` with 2:1-balanced quadtree/octree LOD + post-balance `[0, w]` frustum culling + edge stitching, `SimpleMeshGeometry`, and `CustomMeshGeometry` replacing placeholder VAT geometry).
- [x] 2.2 Abstract `OceanWaterBody`, `RiverWaterBody`, `LakeWaterBody`, and `WaterfallWaterBody` behind `IWaterBody`/`IWaterBodySurface`, add local/world `modelMatrix` support on River/Waterfall, fix `gerstner.waveCount` reset, remove dead W2/W3 placeholders, extract `WaterValidation.h`, and keep `WaterSession` free of `WaveParticle` coupling.
- [x] 2.3 Implement deterministic sync contracts (`WaterSync.h`: `WaterSessionSyncState`, `WaveParticleSyncState`, `WaterClockSyncPayload`) and transactional `ExportSyncState`/`ApplySyncState` on `WaterSession` with late-arriving disturbance reconstruction.
- [x] 2.4 Verify `Water.InterfaceTest` and `WaterTest` covering simulator/geometry decoupling, quadtree/octree LOD, wave clock sync, multi-body sync reconstruction, disturbance routing, local/world surface sampling, buoyancy, swimming, and drifters.

## 3. Assets, metadata, Compute FFT, and TBDR optical rendering

- [x] 3.1 Update `Water.Assets.Static` (`WaterArchive` v3) polymorphic codecs and `Water.Metadata` reflection registration (including `"AuroraMesh"` and `"AuroraTexture"` `ASSET_TYPE` annotations and `.EnumRange(..., END)` bounds across all 11 `WaterDebugView` modes, `END = 12`).
- [x] 3.2 Implement 3-cascade 256×256 JONSWAP Compute FFT (`WaterFftHorizontal.slang` `CSInitSpectrum`/`CSMain`, `WaterFftVertical.slang`, `WaterFftMip.slang` + persistent `H0` atlas), conservative 5-mip Hi-Z (`WaterHiZ.slang`), GPU compute meshlet culling + indirect draw (`WaterMeshletCull.slang`), capped half-res `"water.scene.copy"`, TBDR `FrameSubpassChain` with dual-mode `AURORA_TILE_LOCAL_READ` (`"water.depth"` → `"water.surface"` → optional `"water.tsaa.reactive"`), pre-baked 256×256 Voronoi/FBM detail mip chain (foam + caustics), 2-step jittered SSR, underwater Snell's window/TIR shading, `WaterPayload` v4, 11 `WaterDebugView` modes (`WATER_DEBUG_VIEW` variant), `Water.RenderTest`, and `Water.NativeTest`.
- [x] 3.3 Complete `engine/water/resources.json` offline shader cook inventory (`CSInitSpectrum`, `VSReactive`, `WATER_DEBUG_VIEW` on `WaterDepth.slang`, and `AURORA_TILE_LOCAL_READ × WATER_DEBUG_VIEW` on `WaterSurface.slang`).

## 4. Typed World components, drifters, editor debug actions, and render adaptors

- [x] 4.1 Implement `OceanWaterComponent`, `RiverWaterComponent`, `LakeWaterComponent`, `WaterfallWaterComponent` (all with `ITransformEvent` + `HashActorTransform` revision tracking; `modelMatrix` + `CustomMeshGeometry` + `PersistentDataType` asset collectors on River/Waterfall), `WaterSurfaceDrifterComponent` + `WaterDrifterRegistry`, `WaterSystem`, `WaterWorldModule`, `Water.WorldTest` (including `OceanAndLakeTransformChangesUpdateConfigRevisionBoundsAndSampling`), `Water.ModuleTest`, and `WaterAuthoringTest` (`EditorShellTest`).
- [x] 4.2 Implement `WaterFrameEvaluator` (applying `WaterDebugViewOverride`), `WaterRenderSource` (`AuroraMesh` `U16`/`U32` & `AuroraTexture` flow-map resolution across `LOADING`/`LOADED`/`FAILED`, plus same-epoch `releasedResources` lifecycle), `WaterRenderModule`, and `Water.RenderAdaptorTest`.
- [x] 4.3 Implement `Water.Editor` (`WaterEditorService`, `View -> Water Debug` submenu via `EditorActionRegistry`, `SKY_WATER_DEBUG_VIEW` env override) and `Water.EditorTest`.

## 5. Documentation and verification

- [x] 5.1 Sync `docs/features/water-system-design.md`, `openspec/changes/add-water-system/**`, and `openspec/capability-map.json` (`requirements: 4`) with the delivered implementation.
- [x] 5.2 Run `shader_headers.py --check`, `shader_project.py` inventory validation, `test_cmake_source_ownership.py`, all `Water.*`/`WaterAuthoring.*`/`Water.NativeTest` checks, isolated `SKY_BUILD_WATER=OFF` + restored `ON` verification, write `verification.md`, and run `openspec validate add-water-system --strict` (without archiving).
