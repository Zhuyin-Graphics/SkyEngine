# Design: Phase 4A — Multi-Stage `SceneRenderPipeline`, `SceneBlackboard`, `IRenderStageContributor` & Stage Decomposition

## Architecture Overview
Phase 4A decomposes `SceneRenderFeature.cpp` (2,168L) inside `Aurora.Pipeline.Static` into an explicit 11-stage `SceneRenderPipeline` orchestrated around a per-view `SceneBlackboard`, backed by the public `IRenderStageContributor` contract in `Aurora.Renderer.Interface`.

### 1. `IRenderStageContributor` (`engine/aurora/core/include/aurora/renderer/IRenderStageContributor.h`)
- `RenderStage`: 11 ordered stages (`PRE_VIEW_COMPUTE`, `SHADOW`, `DEPTH_PREPASS`, `OPAQUE`, `DECAL`, `LIGHTING_AND_AO`, `SKY_AND_MEDIUM`, `TRANSPARENT`, `TEMPORAL_RESOLVE`, `POST_PROCESS`, `OVERLAY_AND_UI`, `END`).
- `SceneStageViewContext`: borrows view data, current stage handles (`color`, `depth`, `stableDepth`, `temporalResponse`, `hiZ`, `medium`, `mediumLighting`, `mediumQuality`, `jitteredViewProjection`, `stableViewProjection`), and an opaque `void *blackboard` handle for pipeline-level consumers.
- `IRenderStageContributor`: defines identity/order/stage-mask queries and the 7 lifecycle hooks (`OnPrepare`, `OnBuildStage`, `OnFrameCommitted`, `OnFrameDiscarded`, `OnViewDestroyed`, `OnSceneDestroyed`, `OnDeviceReset`) plus `OnRetired`.
- `ISceneRenderExtension` gains a default `virtual IRenderStageContributor *AsStageContributor() noexcept { return nullptr; }` so contributors opt in without RTTI (`dynamic_cast` prohibited).

### 2. `SceneBlackboard` (`engine/aurora/pipeline/include/aurora/pipeline/SceneBlackboard.h`)
- Created per view during `SceneRenderPipeline::BuildView`.
- Separates `jitteredViewProjection`, `stableViewProjection`, `jitteredProjection`, `stableProjection`, `sceneDepth`, and `stableDepth` so downstream stages (`DecalStage`, `TransparentStage`, `TsaaStage`, `PostProcessStage`, `HighlightStage`) never observe accidental side-effect mutations.
- Hosts shared `HiZPyramidResult` published by `GpuOcclusionSystem` so multiple consumers in the same view reuse a single Hi-Z build.
- Supports strongly-typed extensible slots keyed by `SceneExtensionTypeId` (`SetSlot<T>` / `GetSlot<T>`) with zero `dynamic_cast`.

### 3. Stage Decomposition (`engine/aurora/pipeline/src/stages/`)
- `PipelineMath.h`: single shared `InvertMatrix4` helper + frustum/screen-scissor projection helpers.
- `DrawBindingContext.{h,cpp}`: owns Set 0+1 / Set 2 hoisting, Set 3 fast-path (`PerDrawSet3Plan`), `skinningCache`, `instanceCache`, and `SceneMaterialReflectionCache`, shared by Shadow, Opaque, Motion, Transparent, and Highlight stages.
- `ShadowAndLightingStage.{h,cpp}`: owns reusable `ClusteredLightScratch` (2-pass flat counting sort, zero per-cluster heap vectors), camera-frustum-aware `ClusteredLightGridConfig`, CSM cascades, and `SceneEnvironmentRenderer`.
- `OpaqueAndMotionStage.{h,cpp}`: builds `scene.opaque` and optional stable depth pass (`scene.tsaa.overlay.depth`) without mutating blackboard matrices.
- `DecalStage.{h,cpp}`: wraps `SceneDecalRenderer` with projected 8-corner decal AABB frustum culling + tight screen-space scissor rectangles.
- `GiStage.{h,cpp}`: wraps `SceneGiRenderer`, consistently propagates snapped `effectiveSettings` to VCT, and implements `OnViewDestroyed`/`OnSceneDestroyed`/`OnFrameDiscarded` cleanup.
- `TransparentStage.{h,cpp}`: wraps `SceneTransparentRenderer` and binds transparent passes from `SceneBlackboard`.
- `TsaaStage.{h,cpp}`: wraps `SceneTsaaRenderer` with 5-tuple `(scene, entity, subMesh)` `ObjectKey` and Set 2 hoisting in `Motion()`.
- `PostProcessStage.{h,cpp}`: wraps `ScenePostProcessRenderer` (consuming shared `GpuOcclusionSystem` Hi-Z), `SceneBloomRenderer`, and `ToneMap`.
- `HighlightStage.{h,cpp}`: wraps `SceneHighlightRenderer` supporting static, `SKINNED`, and `INSTANCED` selection mask variants using shared skinning/instance upload caches.
- `GpuOcclusionSystem.{h,cpp}`: pipeline-level owner of `SceneOcclusionCuller`, compiling `HiZDownsample.slang` independently of `GpuCull.slang` and caching per-view Hi-Z pyramids on `SceneBlackboard`.

### 4. Shader Fixes
- `Gtao.slang`: integrates cosine-weighted horizon visibility around the slice-projected `viewNormal`, outputs `(ao, linearViewDepth, geometryMask, 1.0)` so `FSComposite` never confuses far geometry with sky under FP16 quantization, and applies relative linear-depth bilateral weighting.
- `Ssr.slang`: uses discontinuity-aware L/R/U/D normal reconstruction, clips rays reflecting toward the camera against the near plane, tests hit thickness in reconstructed world space, and applies `roughnessCutoff` attenuation cleanly.
- `SelectionMask.slang` + `SelectionMask.slang.json` + `engine/aurora/resources.json`: adds `SKINNED` and `INSTANCED` vertex variants matching `Shadow.slang`.
