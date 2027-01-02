## 1. Blind Tests (Physically Isolated Outside Workspace)

- [x] 1.1 Author blind CPU contract test suite (`DecoupleRenderFeaturesBlindTest.cpp`) outside workspace covering `StagedPersistentBuffer` (allocation, growth, discard rollback, multi-view dedup, reset, invalid inputs), `PrepareShaderBatch` (atomic rollback, pre-existing preservation, optional shaders, missing resources), `ResolvePrimaryDirectionalLight` (photometric scaling, medium fallback, non-finite/zero handling), `SceneStageViewContext` (`SetSlot`/`GetSlot`), `ViewportWorldBindingTracker` (sync, prune, unbind, view/scene destruction, recovery across 0-view frames), `SceneExtensionSessionHelper` (session creation, mid-session shader change rejection, atomic rollback, retirement), `FrameOrchestrator` direct lifecycle dispatch to idle `IRenderStageContributor`s, `CpuPickableGeometry` normals/UV extraction, and `WaterFrameSnapshot` + `WaterRenderFeature` discard-safe persistent buffer uploads.
- [x] 1.2 Author blind CMake/layering contract checks verifying all 5 external render features drop `Aurora.Pipeline.Static`, `Water.RenderAdaptor.Static` and `RecastNavigation.Render.Static` drop `Aurora.Adaptor.Static`, `Aurora.WorldBridge.Interface` exports exactly 4 headers, and no `#if defined(SKY_AURORA_WORLD_BRIDGE)` hacks remain.

## 2. Wave 1: L0/L2 Core, Pipeline & WorldBridge Primitives

- [x] 2.1 Promote `SceneMedium.h`, `SceneMediumLayout.h`, and `SceneMedium.cpp` from `Aurora.Pipeline.Static` into `Aurora.Renderer.Interface` + `Aurora.ResourceData.Static`; update `engine/aurora/core/CMakeLists.txt` and `engine/aurora/resources.json`.
- [x] 2.2 Collapse `ISceneRenderExtension` and `SceneRenderStageContext` into unified `IRenderStageContributor`; add `QueryExtensionInterface`, `SceneStageMediumView`, `SceneStageShadowView`, `ScenePrimaryDirectionalLight` (`ResolvePrimaryDirectionalLight`), `SceneStageSlotTable`, and precomputed matrices to `SceneStageViewContext`; remove `void *blackboard` and `BlackboardFromStageContext`.
- [x] 2.3 Dispatch `OnFrameCommitted`, `OnFrameDiscarded`, `OnViewDestroyed`, and `OnSceneDestroyed` directly from `FrameOrchestrator` to registered `IRenderStageContributor`s; remove `SceneRenderPipelineImpl::trackedContributors` and `BuildLegacySceneExtensions`.
- [x] 2.4 Implement `StagedPersistentBuffer` (`<aurora/renderer/StagedPersistentBuffer.h>`), protected `FrameGraphBuildContext::MakePersistentBuffer`, retire `FrameFeaturePrepareContext::WritePersistentBuffer` and `GetBufferDesc`.
- [x] 2.5 Implement `PrepareShaderBatch` in `ShaderTechnique.{h,cpp}` and `ViewportWorldBindingTracker` in `<aurora/renderer/ViewportWorldBindingTracker.h>`.
- [x] 2.6 Implement `SceneExtensionSessionHelper` in `engine/aurora/world_bridge/include/aurora/adaptor/renderer/SceneExtensionSessionHelper.h`.
- [x] 2.7 Extend `CpuPickableGeometry` with optional `normals` and `uvs` and populate them in `AssetResourceFeeder::ExtractPickableGeometry`.

## 3. Wave 2: External Render Features & Render Adapters

- [x] 3.1 Migrate `Water.Render.Static` (`WaterRenderFeature` -> `IRenderStageContributor`, zero-copy `WaterFrameSnapshot`, `StagedPersistentBuffer`, `PrepareShaderBatch`, slot-based `Fetch(slot)`, remove `customMeshMutex`/`RegisterCustomMesh`/`PruneCustomMeshes`, drop `Aurora.Pipeline.Static`, decompose into `WaterProceduralAssets.cpp`, `WaterFftPass.cpp`, `WaterMeshletCuller.cpp`, `WaterSurfacePass.cpp` with unified `BindWaterDepthPass`).
- [x] 3.2 Migrate `Water.RenderAdaptor.Static` (`WaterRenderSource` -> `SceneExtensionSessionHelper` + `ISceneResourceSource::ResolveImage` / `ResolveMeshGeometry` + `SubscribeCpuGeometry`, drop `Aurora.Adaptor.Static` onto `Aurora.WorldBridge.Interface`).
- [x] 3.3 Migrate `Weather.Render.Static` & `Weather.RenderAdaptor.Static` (single `IRenderStageContributor`, drop `Aurora.Pipeline.Static`, delete dead wire-byte codec in `EnvironmentPayload.cpp`, adopt `PrepareShaderBatch` and `SceneExtensionSessionHelper`).
- [x] 3.4 Migrate `Particle.RenderFeature.Static` & `ParticleRenderSource` (single `IRenderStageContributor`, drop `Aurora.Pipeline.Static`, remove `#if defined(SKY_AURORA_WORLD_BRIDGE)`, delete dead wire-byte codec in `ParticleRenderPayload.cpp`, adopt `StagedPersistentBuffer` in `MeshRendererBackend` and `GpuParticleSimulator` program atlases, `PrepareShaderBatch`, and `SceneExtensionSessionHelper`).
- [x] 3.5 Migrate `Terrain.RenderFeature.Static`, `Vegetation.RenderFeature.Static`, and `RecastNavigation.Render.Static` (single `IRenderStageContributor`, drop `Aurora.Pipeline.Static` / `Aurora.Adaptor.Static`, remove `#if defined(SKY_AURORA_WORLD_BRIDGE)`, adopt `SceneStageViewContext::primaryLight`, `StagedPersistentBuffer`, `PrepareShaderBatch`, `ViewportWorldBindingTracker`, and `SceneExtensionSessionHelper`).

## 4. Wave 3: Existing Tests, Configuration Contracts & Verification

- [x] 4.1 Update `python/tests/test_aurora_configuration.py` for new link-closure bans, 4 WorldBridge headers, `SceneMedium.cpp` owner, and Water/Recast checks.
- [x] 4.2 Migrate existing Aurora, Water, Weather, Particle, Terrain, Vegetation, and Recast tests to unified `IRenderStageContributor`, `SceneStageViewContext`, `WaterFrameSnapshot`, and `FramePersistentBuffer` mock helpers.
- [x] 4.3 Re-introduce physically isolated blind tests, run full `ALL_BUILD` (0 errors), full CPU CTest suite, GPU CTest suite, Python test suite (`module_manifests.py`, `shader_headers.py`, `shader_project.py`, `unittest`), and `openspec validate --all --strict`.
- [x] 4.4 Run independent dual-track diff review (cross-platform CI / CMake / header hygiene + Spec parity / memory/lifetime safety), fix all P0/P1 findings, and re-verify.
