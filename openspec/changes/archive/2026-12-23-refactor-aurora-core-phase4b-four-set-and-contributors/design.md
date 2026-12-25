# Design: Phase 4B — 4-Set Binding Layout, SceneMedium Relocation, and Multi-Stage External Contributors

## 1. 4-Set Resource Binding Table

### Set 0 — View-Invariant Read-Only State (`0..19`)
| Binding | Name | Type | Declaration Header | Consumers |
|---:|---|---|---|---|
| 0 | `gGlobal` | `ConstantBuffer<GlobalParams>` | `GlobalBlock.h` | ViewCore (all scene passes) |
| 1 | `gPointClampSampler` | `SamplerState` | `GlobalBlock.h` | ViewCore (D32/point reads) |
| 2 | `gSceneLights` | `StructuredBuffer<float4>` | `SceneLightingPass.h` | ViewLit |
| 3 | `gLightClusters` | `StructuredBuffer<float4>` | `SceneLightingPass.h` | ViewLit |
| 4 | `gSceneLighting` | `ConstantBuffer<SceneLightingParams>` | `SceneLightingPass.h` | ViewLit |
| 5 | `gShadowImage` | `Texture2DArray<float>` | `SceneLightingPass.h` | ViewLit |
| 6 | `gShadowSampler` | `SamplerState` | `SceneLightingPass.h` | ViewLit |
| 7 | `gSceneEnvironment` | `ConstantBuffer<SceneEnvironmentParams>` | `SceneEnvironmentPass.h` | ViewLit |
| 8 | `gDiffuseIrradiance` | `Texture2D<float4>` | `SceneEnvironmentPass.h` | ViewLit |
| 9 | `gSpecularEnvironment` | `Texture2D<float4>` | `SceneEnvironmentPass.h` | ViewLit |
| 10 | `gBrdfIntegration` | `Texture2D<float4>` | `SceneEnvironmentPass.h` | ViewLit |
| 11 | `gEnvironmentSampler` | `SamplerState` | `SceneEnvironmentPass.h` | ViewLit |
| 12 | `gBrdfSampler` | `SamplerState` | `SceneEnvironmentPass.h` | ViewLit |
| 13 | `gMediumTransmittance` | `Texture2D<float4>` | `SceneEnvironmentPass.h` | ViewLit |
| 14 | `gCloudOpticalDepth` | `Texture2D<float4>` | `SceneEnvironmentPass.h` | ViewLit |
| 15 | `gSceneGi` | `ConstantBuffer<SceneGiParams>` | `SceneGiPass.h` | ViewLit + GI producers |
| 16 | `gGiIrradiance` | `Texture2D<float4>` | `SceneGiPass.h` | ViewLit + GI integrate |
| 17 | `gGiDistance` | `Texture2D<float4>` | `SceneGiPass.h` | ViewLit + GI integrate |
| 18 | `gGiVctVolume` | `Texture2D<float4>` | `SceneGiPass.h` | ViewLit + VCT probe trace |
| 19 | `gGiSampler` | `SamplerState` | `SceneGiPass.h` | ViewLit + GI/VCT |

**Read/Write Cycle Safety**:
- `Shadow.slang` and `Motion.slang` only declare `ShadowPass`/`MotionPass` (Set 1:0) + Set 3 (+ optional `GlobalBlock` Set 0:0..1), never binding `gShadowImage` or GI textures.
- `SceneVct.slang` (`FSVoxelize`, `FSRelight`, `FSFilter`, `FSPack`) never binds `gGiVctVolume` while writing to it; `FSRelight` and `FSFilter` write to transient per-level targets `tmp[0..6]`, and a single `FSPack` raster pass (`LoadOp::CLEAR`, 7 scissored draws) packs all 7 levels into the single persistent `gGiVctVolume` atlas.

**SampledImage Budget**:
- Set 0 ViewLit: 1 (shadow) + 5 (env/medium) + 3 (GI/VCT) = **9** sampled images.
- `LitPbr.slang` Set 2: 4 PBR textures -> **13 total (`<= 16` Android Vulkan 1.1 guaranteed minimum)**.
- Refractive transparent PBR: 9 + 2 (`gSceneColor`, `gSceneDepth`) + 4 = **15 total (`<= 16`)**.

### Packed VCT Atlas Layout (`gGiVctVolume`)
For `baseN in {32, 64}`, level `0` of extent `(W0, H0) = SceneVctAtlasExtent(baseN)` occupies `(0, 0)`. Levels `1..6` of extents `(Wi, Hi) = SceneVctAtlasExtent(max(1, baseN >> i))` are packed horizontally at `y = H0`, `x = sum_{k=1}^{i-1} Wk`. Total atlas extent is `(max(W0, sum(W1..6)), H0 + H1)` (`512x640` for `baseN = 64`, `256x192` for `baseN = 32`). Because `VctSampleLevel` clamps `p.xy + 0.5` inside `[0.5, n - 0.5]`, bilinear filtering never crosses tile or level boundaries. `SceneGiParams.vctAtlas` carries `{atlasWidth, atlasHeight, packOffsetX, packOffsetY}`.

### Set 1 — Independent Per-Pass Local Space (`0..N`)
- `OpaquePass.h`: `(1, 0) gOpaquePass`.
- `TransparentPass.h`: `(1, 0) gTransparentPass`, `(1, 1) gSceneColor`, `(1, 2) gSceneDepth`, `(1, 3) gSceneColorSampler`.
- `SceneGiTracePass.h`: `(1, 0) gGiNodes`, `(1, 1) gGiTriangles`, `(1, 2) gGiInstances`, `(1, 3) gGiRays`, `(1, 4) gVctSource`, `(1, 5) gVctTransforms`.
- Dead `ScenePass.h` / `ScenePass.slangh` is removed.
- `Lit.slang` and `Transparent.slang` share `LitShading.slang`, with `Lit.slang` binding `gOpaquePass` and `Transparent.slang` + `Water.slang` binding `gTransparentPass`. `ShadowSampling.slang` accepts explicit `cameraPosition`.

### Set 3 — Per-Draw / Batch (`0..6`)
- Adds `PreviousInstanceBatch.h`: `(3, 6) gPreviousInstanceTransforms` (`StructuredBuffer<float4>`).
- `Motion.slang` (`INSTANCED`) reads `gPreviousInstanceTransforms` for `oldWorld`.
- `SceneTsaaRenderer` retains previous-frame `RenderInstanceData` and allows valid motion across transform revisions when instance count matches.

## 2. `SceneMedium` Relocation to `Aurora.Pipeline.Static`

- Move:
  - `engine/aurora/core/include/aurora/renderer/SceneMedium.h` -> `engine/aurora/pipeline/include/aurora/pipeline/SceneMedium.h`
  - `engine/aurora/core/src/renderer/SceneMedium.cpp` -> `engine/aurora/pipeline/src/SceneMedium.cpp`
  - `engine/aurora/core/include/aurora/shader/SceneMediumLayout.h` -> `engine/aurora/pipeline/include/aurora/pipeline/SceneMediumLayout.h`
  - Export path in `engine/aurora/resources.json`: `aurora/pipeline/SceneMediumLayout.h` -> `aurora/pipeline/SceneMediumLayout.slangh` (removing stale `aurora/shader/SceneMediumLayout.slangh`).
- Remove `#include <aurora/renderer/SceneMedium.h>` and all medium fields/methods from `IRenderFeature.h` and `IRenderStageContributor.h`.
- Add zero-RTTI `virtual const void *QueryExtensionInterface(SceneExtensionTypeId) const noexcept { return nullptr; }` on `ISceneRenderExtension`, and define `ISceneMediumProvider` + `AsSceneMediumProvider()` in `aurora/pipeline/SceneMedium.h`.
- `SceneBlackboard` owns `medium`, `mediumLighting`, `mediumQuality`, plus CSM shadow cascade state (`shadowAtlas`, `shadowResolution`, `shadowCascadeCount`, `shadowCascadeProjections`) so stage contributors access them via `BlackboardFromStageContext(stage)`.
- `Weather.Render.Static` links `Aurora.Pipeline.Static` (alongside `Weather.Interface` and `Aurora.Core.Static`).

## 3. Multi-Stage External Contributors, Zero-Copy Snapshots & Idempotent Imports

### Stage Dispatch & TSAA Reactive Invariant
- `SceneRenderPipeline` executes:
  - `PRE_VIEW_COMPUTE`: Medium LUTs -> GI/VCT -> `PRE_VIEW_COMPUTE` contributors (`Terrain`, `Vegetation`, `Particle` GPU sim)
  - `SHADOW`: Scene lighting + CSM shadow atlas -> `SHADOW` contributors (`Terrain` cascades, `Vegetation` near cascade)
  - `DEPTH_PREPASS`: Optional desktop depth prepass -> `DEPTH_PREPASS` contributors
  - `OPAQUE`: Scene opaque -> `OPAQUE` contributors (`Terrain` order 20, `Vegetation` order 25)
  - `DECAL` -> `LIGHTING_AND_AO` (GTAO) -> TSAA Motion/Reactive init -> `SKY_AND_MEDIUM` (`Weather` order 50 + legacy extensions)
  - When TSAA active: pre-resolve reactive `TRANSPARENT` contributors (`Particle` order 100, writing `color` + `reactiveMask` before `MeasureSceneExtensions` & `tsaaStage.Resolve`) -> `TEMPORAL_RESOLVE` -> post-TSAA non-reactive `TransparentStage` + non-reactive `TRANSPARENT` contributors.
  - When TSAA inactive: `TransparentStage` -> all `TRANSPARENT` contributors -> `MeasureSceneExtensions`.
  - `POST_PROCESS` -> `OVERLAY_AND_UI`.

### Contributor Migrations
- **Terrain (`plugins/terrain/adaptor`)**: Implements `IRenderStageContributor` (`PRE_VIEW_COMPUTE | SHADOW | OPAQUE`), `TerrainFrameSnapshot` zero-copy payload with `TRN1` wire fallback, CSM shadow rendering via `depthShader` (`FSDepth`), and commit-tracked idempotent `ImportBuffer` / `ImportPersistentImage` (removing `blockImportedGraphId` & `importedGraphId`).
- **Vegetation (`plugins/vegetation/adaptor`)**: Implements `IRenderStageContributor` (`PRE_VIEW_COMPUTE | SHADOW | OPAQUE`), `VegetationFrameSnapshot` zero-copy payload with `VEG1` wire fallback, near-cascade CSM shadow casting via `depthShader` (`FSDepth`), and commit-tracked idempotent `ImportBuffer` (removing `meshImportedGraphId`).
- **Weather (`engine/weather/render` & `adaptor/render`)**: Implements `IRenderStageContributor` (`SKY_AND_MEDIUM`) + `ISceneMediumProvider`, `EnvironmentFrameSnapshot` zero-copy payload with POD fallback, reads medium/LUTs from `SceneBlackboard`, and compiles `FSReactive` directly without scanning foreign payloads' `conservativeRasterVisibility`.
- **Particle (`engine/particle/adaptor/render`)**: Implements `IRenderStageContributor` (`PRE_VIEW_COMPUTE | TRANSPARENT`), `ParticleFrameSnapshot` zero-copy payload with v4 binary fallback, eliminates `GpuParticleSimulator`'s unconditional dummy `context.Upload()` probe and all `cachedGraphId` fields in `GpuParticleSimulator` & `MeshRendererBackend` by keying per-frame dedup on `packetSequence` and committing buffer initialization in `OnFrameCommitted` / rolling back in `OnFrameDiscarded`.
- **Game Template**: Add `TerrainRender`, `Terrain.AuroraRender`, `VegetationRender`, `Vegetation.AuroraRender` to `engine/templates/game/configs/modules_game.json`.
