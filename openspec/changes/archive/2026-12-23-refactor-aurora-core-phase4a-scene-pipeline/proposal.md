# Proposal: Refactor Aurora Render Core Phase 4A — Multi-Stage `SceneRenderPipeline`, `SceneBlackboard`, `IRenderStageContributor` & Pipeline Bug Fixes

## Why
`SceneRenderFeature.cpp` (2,168 lines) currently concentrates 8 sub-renderers, draw-binding caches, extension multiplexing, lighting/shadows, decals, TSAA, post-processing, and highlights into a single monolith that forces all external extensions into one post-opaque slot (`BuildSceneExtensions()`). Alongside this structural bottleneck, several active rendering defects remain in the pipeline layer: 3,072 per-view heap vector allocations and behind-camera light mirroring in `SceneLightClusterer`, missing scene identity in TSAA `ObjectKey` and `ensureStableDepth()` mutating `params.viewProjection` as a side effect, unused `viewNormal` and FP16 depth quantization sky misclassification in `Gtao.slang`, ignored `roughnessCutoff` and unclipped near-plane rays in `Ssr.slang`, full-screen $O(N \times W \times H)$ decal overdraw, `SceneGiRenderer` passing unsnapped `settings` to VCT and leaking per-view GPU textures on view/scene destruction, `SceneHighlightRenderer` dropping skinning and instancing, and `SceneOcclusionCuller` trapped privately inside `ScenePostProcessRenderer`.

## What Changes
1. **Multi-Stage Contributor Contract (`Aurora.Renderer.Interface`)**:
   - Add `engine/aurora/core/include/aurora/renderer/IRenderStageContributor.h` defining the 11-stage `RenderStage` enum (`PRE_VIEW_COMPUTE` through `OVERLAY_AND_UI`, exclusive `END`), `RenderStageMask`, `SceneStageViewContext`, and `IRenderStageContributor` with complete 7-hook lifecycle (`OnPrepare`, `OnBuildStage`, `OnFrameCommitted`, `OnFrameDiscarded`, `OnViewDestroyed`, `OnSceneDestroyed`, `OnDeviceReset`).
   - Add zero-RTTI `AsStageContributor()` hook on `ISceneRenderExtension` so existing extensions run seamlessly while Phase 4B migrates external plugins.
2. **Per-View `SceneBlackboard` & 11-Stage `SceneRenderPipeline` (`Aurora.Pipeline.Static`)**:
   - Add `SceneBlackboard` (typed core per-view slots + extensible `SceneExtensionTypeId` custom slots, zero `dynamic_cast`) and `SceneRenderPipeline` (11-stage orchestrator with mobile TBDR depth-prepass skip awareness and explicit separation of jittered vs stable view projections).
   - Decompose `SceneRenderFeature.cpp` (2,168L -> ~160L factory + view-input codec) into modular stage units under `engine/aurora/pipeline/src/stages/`: `DrawBindingContext`, `ShadowAndLightingStage`, `OpaqueAndMotionStage`, `DecalStage`, `GiStage`, `TransparentStage`, `TsaaStage`, `PostProcessStage`, and `HighlightStage`.
   - Support zero-copy typed `ISceneExtensionSnapshot` payloads alongside backward-compatible wire codecs, and replace raw byte-offset reads (`+4`/`+32`) in `Prepare()`.
3. **Shared `GpuOcclusionSystem` & Flat `SceneLightClusterer`**:
   - Extract `GpuOcclusionSystem` out of `ScenePostProcessRenderer` into a pipeline-level shared service publishing `HiZPyramidResult` on `SceneBlackboard` (split `PrepareHiZ` vs `PrepareGpuCull` so SSR no longer compiles unused `GpuCull.slang`).
   - Refactor `SceneLightClusterer` to use flat 2-pass counting-sort scratch buffers (`ClusteredLightScratch`, eliminating 3,072 `std::vector` heap allocations per view), proper signed forward depth culling (no behind-camera mirroring), and frustum-derived near/far bounds.
4. **Targeted Pipeline Stage Bug Fixes**:
   - **Decal**: Shared `PipelineMath.h` `InvertMatrix4`, frustum culling, and projected screen-space AABB scissor tightening per decal (eliminating $O(N \times W \times H)$ overdraw with pixel-exact output).
   - **GI**: Consistently pass snapped `effectiveSettings` into VCT `NeedsUpdate`/`HasContentChanges`/`Build` and wire `OnViewDestroyed`/`OnSceneDestroyed`/`OnFrameDiscarded` cleanup to eliminate persistent texture leaks.
   - **TSAA**: Include `(scene.index, scene.generation)` in `ObjectKey`, add Set 2 hoisting to `Motion()`, and eliminate `ensureStableDepth()` side-effect mutation of `params.viewProjection`.
   - **GTAO**: Project `viewNormal` onto each horizon slice per Ground-Truth AO, store linear view depth + explicit geometry mask in `aoImg.gb` to eliminate FP16 depth sky misclassification, and use consistent clip-space inverse projection.
   - **SSR**: Enforce `roughnessCutoff` attenuation, clip rays reflecting toward the camera against the near plane, use discontinuity-aware L/R/U/D normal reconstruction, linear world-space thickness comparison, and consistent depth/projection matrices from `SceneBlackboard`.
   - **Highlight**: Add `SKINNED` and `INSTANCED` variants to `SelectionMask.slang` + `resources.json` and pass skeletal palettes and instance transform buffers from `DrawBindingContext` so skinned and instanced entities highlight in their true posed/instanced transforms.

## Impact
- **Target Boundaries**: Zero target dependency or module ownership changes (purely inside `Aurora.Renderer.Interface` and `Aurora.Pipeline.Static` + Aurora shaders/tests).
- **Backward Compatibility**: `CreateSceneRenderFeature`, `RegisterScenePass`, all `ISceneRenderExtension` plugins, all wire codecs, and all GPU profile labels remain 100% compatible.
