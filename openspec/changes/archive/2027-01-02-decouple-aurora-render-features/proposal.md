# Change: Decouple External Aurora Render Features & Govern Water Render Layer

## Why

After merging `dedup-aurora-rhi` (PR #150), a 3-track architectural audit of `main` exposed five structural coupling and lifecycle defects across Aurora L2/L3/WorldBridge and external render features:

1. **Inverted L3 Pipeline dependency on all 5 external render features**: `Water.Render.Static`, `Weather.Render.Static`, `Particle.RenderFeature.Static`, `Terrain.RenderFeature.Static`, and `Vegetation.RenderFeature.Static` all link full `Aurora.Pipeline.Static` solely to cast `void *blackboard` to `SceneBlackboard` and read `SceneMedium` / shadow cascade handles / per-view custom slots. None invoke pipeline passes.
2. **Inverted L4 Adaptor dependency on Water and Recast**: `Water.RenderAdaptor.Static` and `RecastNavigation.Render.Static` link full `Aurora.Adaptor.Static` instead of `Aurora.WorldBridge.Interface` (`WaterRenderSource` duplicates ~140 LOC of `MeshAsset`/`Texture` loading and `NavigationRenderBridge.h` includes `RenderSceneBridge.h` solely for `ISceneResourceSource`). Meanwhile `ParticleRenderFeature.h`, `TerrainRenderFeature.h`, and `VegetationRenderFeature.h` rely on a fragile `#if defined(SKY_AURORA_WORLD_BRIDGE)` conditional include hack.
3. **Dual scene extension contracts and lifecycle notification gaps**: All external features except Water inherit both `ISceneRenderExtension` and `IRenderStageContributor`; `SceneRenderPipelineImpl::trackedContributors` only updates during `Prepare()`, leaving idle contributors without `OnViewDestroyed` / `OnSceneDestroyed` / `OnFrameDiscarded` notifications. Dead wire-byte codecs remain in `ParticleRenderPayload.cpp` (~510 LOC) and `EnvironmentPayload.cpp` (~65 LOC).
4. **Duplicated L2/WorldBridge infrastructure and live correctness bugs**:
   - Terrain and Vegetation omit `* (1.f / PHYSICAL_LUMINANCE_SCALE)` when reading `RenderLightUnit::PHOTOMETRIC` directional lights, blowing out photometric sun intensity by 1000x; 6 features recompute `sceneToLogical * projection * view`.
   - Five features hand-roll `(BufferHandle, dirty, committed, pendingUploadSeq)` persistent-buffer upload state machines; `WaterRenderFeature` marks `uploaded = true` and retires staging buffers during `Build()` before frame submission, corrupting GPU buffers if a frame is discarded.
   - Twelve+ call sites duplicate `CompileShaderTechnique -> CreateShader -> rollback` loops with drifted error codes.
   - Five `*RenderSource` adapters duplicate `(registeredScene, hostEpoch, shaders)` session validation (Terrain and Vegetation omit `shaderChanged` checks), and Terrain/Vegetation duplicate ~140 LOC of `viewportWorlds`/`retiredViewportWorlds`/`viewBindings` tracking verbatim.
5. **Monolithic legacy WaterRenderFeature**: `WaterRenderFeature.cpp` (3,136 LOC, single 2,032-LOC `Build()`) still uses legacy `ISceneRenderExtension`, wire-byte `WaterPayload` v6, a `std::mutex`-guarded cross-thread `RegisterCustomMesh`/`PruneCustomMeshes` side-channel, 4x copy-pasted depth pass bindings, and the last 4 `PassResourceBindings::Fetch(Name)` calls in the codebase.

## What Changes

- **Zero new CMake targets**; strictly narrow dependency edges and promote pure data/contracts downward:
  - Promote `SceneMedium.h`, `SceneMediumLayout.h`, and `SceneMedium.cpp` from `Aurora.Pipeline.Static` into `Aurora.Renderer.Interface` + `Aurora.ResourceData.Static` (updating `engine/aurora/resources.json` and `MediumParameters.slang` to the canonical `"include": "aurora/renderer/SceneMediumLayout.h"` export so only one `SceneMediumLayout.slangh` is generated).
  - Replace `void *blackboard` on `SceneStageViewContext` with strongly typed L2 `SceneStageMediumView`, `SceneStageShadowView`, `ScenePrimaryDirectionalLight` (pre-scaled by `1 / PHYSICAL_LUMINANCE_SCALE` for `PHOTOMETRIC` lights), `SceneStageSlotTable *slots`, and precomputed clip/view-projection matrices. Remove `Aurora.Pipeline.Static` from all 5 external render feature targets and forbid it in `python/tests/test_aurora_configuration.py`.
  - Extend `CpuPickableGeometry` with optional `normals` and `uvs` (extracted by `AssetResourceFeeder`), migrate `WaterRenderSource` to `ISceneResourceSource::ResolveMeshGeometry` + `SubscribeCpuGeometry` + `ResolveImage`, migrate `NavigationRenderBridge` to `<aurora/adaptor/renderer/ISceneRenderExtensionSource.h>`, remove `Aurora.Adaptor.Static` from `Water.RenderAdaptor.Static` and `RecastNavigation.Render.Static`, and delete the `#if defined(SKY_AURORA_WORLD_BRIDGE)` conditional include hack from `ParticleRenderFeature.h`, `TerrainRenderFeature.h`, and `VegetationRenderFeature.h`.
- **Single scene extension contract (`IRenderStageContributor`) & direct orchestrator lifecycle dispatch**:
  - Retire `ISceneRenderExtension` and `SceneRenderStageContext`; move `QueryExtensionInterface` onto `IRenderStageContributor` (`AsSceneMediumProvider(const IRenderStageContributor &)`), retain `OnMeasureSceneColor` default no-op for TSAA metering, and dispatch `OnFrameCommitted`, `OnFrameDiscarded`, `OnViewDestroyed`, and `OnSceneDestroyed` directly from `FrameOrchestrator` (removing `SceneRenderPipelineImpl::trackedContributors`).
  - Delete dead wire-byte codecs in `ParticleRenderPayload.cpp` and `EnvironmentPayload.cpp` (both use zero-copy typed snapshots exclusively).
- **Extract 4 shared L2 / WorldBridge primitives**:
  - L2 `StagedPersistentBuffer` (wrapping RAII `FramePersistentBuffer` with `EnsureUploaded` / `ImportExisting` / `OnFrameCommitted` / `OnFrameDiscarded` / `Reset`) plus protected `FrameGraphBuildContext::MakePersistentBuffer` factory for test mocks; retire `FrameFeaturePrepareContext::WritePersistentBuffer` and `GetBufferDesc`; adopt in Water, Terrain, Vegetation, Particle `MeshRendererBackend`, and `GpuParticleSimulator` program atlases.
  - L2 `PrepareShaderBatch` in `<aurora/shader/ShaderTechnique.h>` with atomic rollback on required failure and optional-entry support.
  - L2 `ViewportWorldBindingTracker` in `<aurora/renderer/ViewportWorldBindingTracker.h>` shared by Terrain and Vegetation.
  - WorldBridge `SceneExtensionSessionHelper<FeatureType>` in `<aurora/adaptor/renderer/SceneExtensionSessionHelper.h>` shared by Water, Weather, Particle, Terrain, and Vegetation.
- **Govern & decompose `WaterRenderFeature`**:
  - Migrate `WaterRenderFeature` to pure `IRenderStageContributor` (`RenderStage::SKY_AND_MEDIUM`, order 75) + zero-copy `WaterFrameSnapshot` (removing `customMeshMutex`, `RegisterCustomMesh`, `HasCustomMesh`, `PruneCustomMeshes`, and wire-byte `WaterPayload` v6 framing while preserving all validation/anomaly checks, `WaterArchive` v5, `WaterSessionSyncState`, 5-mip `WaterHiZ.slang`, half-res `"water.scene.copy"`, and TBDR `FrameSubpassChain`).
  - Fix the premature `uploaded = true` GPU discard bug via `StagedPersistentBuffer` + `OnFrameCommitted`/`OnFrameDiscarded`.
  - Replace all 4 `PassResourceBindings::Fetch(Name)` calls with slot-based `Fetch(slot)`.
  - Split `WaterRenderFeature.cpp` into 4 cohesive internal units (`WaterProceduralAssets`, `WaterFftPass`, `WaterMeshletCuller`, `WaterSurfacePass` with unified `BindWaterDepthPass` replacing 4x duplication).

## Impact

- **Affected specs**: `aurora-renderer`, `water`
- **Affected modules**: `engine/aurora/{core,pipeline,world_bridge,adaptor}`, `engine/water/{render,adaptor/render}`, `engine/weather/{render,adaptor/render}`, `engine/particle/adaptor/render`, `plugins/terrain/adaptor`, `plugins/vegetation/adaptor`, `plugins/recast/render`, `python/tests/test_aurora_configuration.py`
- **Non-goals**: Do not touch `WaterArchive` v5 / `WaterSessionSyncState` codecs, Water's 5-mip `WaterHiZ.slang`, Water's half-res `"water.scene.copy"`, TBDR `FrameSubpassChain`, or unrelated B2/B3 pipeline/RHI refactors.
