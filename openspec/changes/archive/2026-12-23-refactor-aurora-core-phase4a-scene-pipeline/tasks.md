## 1. OpenSpec & Architecture Alignment
- [x] 1.1 Audit `engine/aurora/pipeline/`, external render features, and `engine/aurora/adaptor/`
- [x] 1.2 Validate `refactor-aurora-core-phase4a-scene-pipeline` OpenSpec artifacts via `openspec validate`

## 2. Public Contributor Contract, `SceneBlackboard` & `SceneRenderPipeline` Interface
- [x] 2.1 Add `engine/aurora/core/include/aurora/renderer/IRenderStageContributor.h` and zero-RTTI `AsStageContributor()` hook on `ISceneRenderExtension`
- [x] 2.2 Add `engine/aurora/pipeline/include/aurora/pipeline/SceneBlackboard.h` and `SceneRenderPipeline.h`

## 3. Shared `GpuOcclusionSystem`, `PipelineMath` & Flat `SceneLightClusterer`
- [x] 3.1 Add `engine/aurora/pipeline/src/PipelineMath.h` (single shared `InvertMatrix4`, decal screen-scissor AABB projection)
- [x] 3.2 Refactor `SceneLightClusterer.{h,cpp}` with reusable flat `ClusteredLightScratch` (eliminating 3,072 heap vectors/view) and signed forward-depth culling
- [x] 3.3 Split `SceneOcclusionCuller::PrepareHiZ` / `PrepareGpuCull` and create shared `GpuOcclusionSystem.{h,cpp}` publishing Hi-Z on `SceneBlackboard`

## 4. Decompose `SceneRenderFeature` into Focused Stages & 11-Stage `SceneRenderPipeline`
- [x] 4.1 Extract `stages/DrawBindingContext.{h,cpp}`, `stages/ShadowAndLightingStage.{h,cpp}`, `stages/OpaqueAndMotionStage.{h,cpp}`, `stages/DecalStage.{h,cpp}`, `stages/GiStage.{h,cpp}`, `stages/TransparentStage.{h,cpp}`, `stages/TsaaStage.{h,cpp}`, `stages/PostProcessStage.{h,cpp}`, and `stages/HighlightStage.{h,cpp}`
- [x] 4.2 Implement `SceneRenderPipeline.cpp` orchestrating all 11 stages and slim `SceneRenderFeature.cpp` to factory + view-input codec (removing raw byte-offset reads in `Prepare()` and adding typed `ISceneExtensionSnapshot` support)

## 5. Pipeline Stage & Shader Bug Fixes
- [x] 5.1 Tighten decal rasterization with frustum culling + screen-space AABB scissors in `SceneDecalRenderer.cpp`
- [x] 5.2 Fix `SceneGiRenderer` `followCamera` VCT snapped-settings propagation and wire `OnViewDestroyed` / `OnSceneDestroyed` / `OnFrameDiscarded` cleanup
- [x] 5.3 Fix `SceneTsaaRenderer` 5-tuple `ObjectKey`, add Set 2 hoisting in `Motion()`, and eliminate `ensureStableDepth()` matrix mutation side effects
- [x] 5.4 Fix `Gtao.slang` (`viewNormal` slice projection, linear depth + explicit geometry mask) and `Ssr.slang` (`roughnessCutoff`, near-plane ray clipping, discontinuity-aware normals, linear thickness) and update CPU reference parity where applicable
- [x] 5.5 Add `SKINNED` and `INSTANCED` variants to `SelectionMask.slang`, `SelectionMask.slang.json`, `engine/aurora/resources.json`, and wire them in `SceneHighlightRenderer`

## 6. Verification & Confirmation Gate
- [x] 6.1 Add unit tests covering `SceneBlackboard`, `IRenderStageContributor` dispatch, flat clusterer behind-camera culling, decal scissor/cull, GI cleanup, TSAA multi-scene keys, GTAO/SSR fixes, and Highlight skinned/instanced variants
- [x] 6.2 Build and run all CPU + GPU test suites (`Aurora.PipelineTest` + all 6 ShaderTargets shards, `Aurora.Pipeline.GpuTest`, `Aurora.CoreTest`, `Aurora.AdaptorTest`, `Aurora.Renderer.*Test`, `Aurora.Renderer.GpuSubmissionTest`, `Weather.NativeTest`, `Terrain.NativeTest`, `Vegetation.NativeTest`, `Particle.RenderTest`), plus `openspec validate`, `test_cmake_source_ownership.py`, and ASCII/coding-rule checks
- [x] 6.3 Present verification summary, archive readiness, proposed commit message + file list, and Phase 4B/4C target-move notice for user confirmation
