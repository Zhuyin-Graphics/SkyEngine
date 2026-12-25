## ADDED Requirements

### Requirement: Multi-stage scene pipeline, blackboard, and contributor contract
Aurora SHALL provide an 11-stage `SceneRenderPipeline` orchestrated around a per-view `SceneBlackboard` and a public `IRenderStageContributor` contract in `Aurora.Renderer.Interface`, replacing the monolithic `SceneRenderFeature` implementation while preserving backward compatibility for existing `ISceneRenderExtension` callers and GPU profile labels.

#### Scenario: Multi-stage contributor lifecycle and blackboard isolation
- **WHEN** `SceneRenderPipeline` executes a view with `SceneBlackboard` and registered stage contributors
- **THEN** contributors are dispatched in deterministic `(stage, order, name)` order across the 11 `RenderStage` values (`PRE_VIEW_COMPUTE` through `OVERLAY_AND_UI`) with `END` as an exclusive sentinel
- **AND** `SceneBlackboard` keeps jittered and stable projection/depth handles explicitly separated so building stable overlay depth never mutates another stage's matrix
- **AND** view destruction, scene destruction, and frame discard propagate cleanly to both `TsaaStage` and `GiStage` without leaking persistent GPU histories.

#### Scenario: Shared GPU occlusion system and zero-heap light clustering
- **WHEN** a view computes clustered lights or requests Hi-Z / GPU occlusion culling
- **THEN** `SceneLightClusterer` bins punctual lights using reusable flat scratch storage without per-cluster heap vector allocations and culls lights strictly behind the camera instead of mirroring them into positive depth slices
- **AND** `GpuOcclusionSystem` prepares Hi-Z independently from GPU cull shaders and publishes per-view Hi-Z results on `SceneBlackboard` for shared reuse across stages.

#### Scenario: Stage correctness for decals, GTAO, SSR, GI clipmap, TSAA keys, and highlights
- **WHEN** views exercise deferred decals, GTAO, Hi-Z SSR, follow-camera GI, multi-scene TSAA, or skinned/instanced selection highlights
- **THEN** decals outside the camera frustum are culled and visible decals restrict rasterization with projected screen-space AABB scissors
- **AND** `Gtao.slang` integrates horizons relative to the reconstructed `viewNormal` and encodes linear depth with an explicit sky mask to avoid FP16 sky misclassification
- **AND** `Ssr.slang` honors `roughnessCutoff`, clips rays reflecting toward the near plane, and uses discontinuity-aware normals and linear thickness checks
- **AND** `SceneGiRenderer` forwards snapped clipmap `effectiveSettings` consistently into VCT update and build paths
- **AND** `SceneTsaaRenderer` keys object history by `(scene, entity, subMesh)` to prevent multi-scene collisions
- **AND** `SceneHighlightRenderer` renders skinned and instanced selected entities through `SKINNED` and `INSTANCED` `SelectionMask.slang` variants using their posed palettes and instance buffers.
