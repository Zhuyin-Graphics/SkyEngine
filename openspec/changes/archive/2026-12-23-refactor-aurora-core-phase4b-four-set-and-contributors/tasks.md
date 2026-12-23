# Tasks: Phase 4B — 4-Set Binding Layout, SceneMedium Relocation, and Multi-Stage External Contributors

## 1. 4-Set Binding Layout & VCT Compaction
- [x] 1.1 Delete dead `ScenePass.h` and `ScenePass.slangh`; remove from `engine/aurora/resources.json` and `SharedPassHeadersTest.cpp`.
- [x] 1.2 Move `SceneLightingPass` (`0:2..6`), `SceneEnvironmentPass` (`0:7..14`), and consumer `SceneGiPass` (`0:15..19`, replacing `gVct0..6` with `gGiVctVolume` + `vctAtlas` uniform field) into Set 0.
- [x] 1.3 Add `SceneGiTracePass.h` (`1:0..5`: `gGiNodes`, `gGiTriangles`, `gGiInstances`, `gGiRays`, `gVctSource`, `gVctTransforms`) and update `SceneGi.slang`, `SceneVct.slang` (`FSPack`), `SceneVctCommon.slang`, `SceneGiRenderer`, and `SceneVctRenderer` to pack all 7 VCT levels into one persistent `Texture2D`.
- [x] 1.4 Rebase `TransparentPass.h` to Set 1 (`1:0..3`); extract shared `LitShading.slang`, parameterize `ShadowSampling.slang` with `cameraPosition`, migrate `Transparent.slang` and `Water.slang` to `TransparentPass.slangh`, and remove the `OpaquePass` fallback hack from `DrawBindingContext`.
- [x] 1.5 Add `PreviousInstanceBatch.h` (`3:6 gPreviousInstanceTransforms`), update `Motion.slang` and `SceneTsaaRenderer` for accurate instanced TSAA motion vectors.
- [x] 1.6 Regenerate all `.slangh` exports via `ShaderHeaders.Update`, run `ShaderHeaders.Check` and `test_shader_headers.py`, and add a sampled-image budget assertion (`<= 16`) for all built-in material shaders in `SharedPassHeadersTest.cpp`.

## 2. Relocate `SceneMedium` from `Core` to `Pipeline`
- [x] 2.1 Move `SceneMedium.{h,cpp}` and `SceneMediumLayout.h` to `engine/aurora/pipeline`, update `engine/aurora/resources.json`, remove stale `aurora/shader/SceneMediumLayout.slangh`, and update all `#include` paths.
- [x] 2.2 Remove `SceneMedium` dependency and `DescribeMedium` from `IRenderFeature.h` and `IRenderStageContributor.h`; add zero-RTTI `QueryExtensionInterface` on `ISceneRenderExtension` and `ISceneMediumProvider` in `aurora/pipeline/SceneMedium.h`.
- [x] 2.3 Expose shadow cascade plan metadata on `SceneBlackboard` and link `Weather.Render.Static` to `Aurora.Pipeline.Static`; update `SceneRenderPipeline`, `SceneViewSettingsTest`, and `RendererRuntimeFeatureTest`.

## 3. Migrate External Contributors to Multi-Stage `IRenderStageContributor`
- [x] 3.1 Update `SceneRenderPipeline` to dispatch reactive `TRANSPARENT` contributors pre-TSAA-resolve and non-reactive `TRANSPARENT` contributors post-resolve (preserving non-TSAA order).
- [x] 3.2 Migrate `TerrainRenderFeature` to `IRenderStageContributor` (`PRE_VIEW_COMPUTE | SHADOW | OPAQUE`), enable CSM shadow casting via `depthShader`, add `TerrainFrameSnapshot`, and remove `blockImportedGraphId` / `importedGraphId` hacks using commit-tracked idempotent imports.
- [x] 3.3 Migrate `VegetationRenderFeature` to `IRenderStageContributor` (`PRE_VIEW_COMPUTE | SHADOW | OPAQUE`), enable near-cascade CSM shadow casting via `depthShader`, add `VegetationFrameSnapshot`, remove `meshImportedGraphId`, and update `engine/templates/game/configs/modules_game.json`.
- [x] 3.4 Migrate `EnvironmentRenderFeature` to `IRenderStageContributor` (`SKY_AND_MEDIUM`) + `ISceneMediumProvider`, add `EnvironmentFrameSnapshot`, read medium from `SceneBlackboard`, and remove foreign `conservativeRasterVisibility` scanning in `Prepare()`.
- [x] 3.5 Migrate `ParticleRenderFeature` to `IRenderStageContributor` (`PRE_VIEW_COMPUTE | TRANSPARENT`), add `ParticleFrameSnapshot`, eliminate `GpuParticleSimulator`'s dummy `context.Upload()` probe and all `cachedGraphId` hacks in `GpuParticleSimulator` and `MeshRendererBackend` using `packetSequence` + commit-tracked idempotent imports.

## 4. Build, Test, and Verification
- [x] 4.1 Build all affected targets and run full CPU + GPU test suites (Aurora Pipeline/Core/Adaptor/Renderer/GpuSubmission, Weather, Terrain, Vegetation, Particle, EditorRender, shader headers, CMake ownership).
- [x] 4.2 Run `openspec validate`, ASCII-only check, and coding-rule audit (`throw`/`try`/`catch`, `dynamic_cast`).
