# Proposal: Phase 4C — Thin Aurora.Adaptor, Dynamic Contributor Registry, Editor Render Separation & Clean Boundaries

## Why

With Phases 0 through 4B complete, Aurora's RHI/FrameGraph backend, multi-threaded core runtime, 4-set binding model, and 11-stage `SceneRenderPipeline` are cleanly structured, but `Aurora.Adaptor` and `EditorRender` still carry several boundary violations and structural debt:

1. **Over-broad CMake link edges**: `Aurora.Assets.Static` still links `Aurora.Core.Static` only for five pure-CPU settings validators, and `JoltPhysics.Render.Static` links all of `Aurora.Adaptor.Static` despite only reading `MeshAssetData`.
2. **Hardcoded plugin feature slots**: `BuiltinRenderFeatureIndex` in `engine/aurora/adaptor` hardcodes slot indices (`PARTICLE = 9`, `WEATHER = 10`, `TERRAIN = 11`, `VEGETATION = 12`) for external subsystems/plugins.
3. **Duplicated host driver plumbing and dual scene source interfaces**: `AuroraModule` and `EditorRenderer` duplicate delta clamping/accumulation, development shader cache startup/shutdown, in-flight packet submission, light-input extraction, and `SceneExtensionRetirementQueue` draining, while `AuroraModule` juggles two overlapping producer contracts (`ILauncherSceneSession` / `ILauncherSceneSource` and `IRuntimeSceneSource`).
4. **Monolithic bridge/asset files & duplicate Editor `SceneAssetSource`**: `RenderSceneBridge.cpp` (~1,589 lines) and `SceneAssetSource.cpp` (~1,382 lines) mix multiple concerns, and `EditorRenderer::Init()` constructs two separate `SceneAssetSource` instances (each spawning its own compiler thread and 1 GiB CPU cache) for the main viewport and preview sessions.
5. **Editor-only UI and picking snapshot logic inside runtime `Aurora.Adaptor`**: `UiRenderFeature` and CPU picking `SceneGeometrySnapshot` tracking live inside runtime `Aurora.Adaptor.Static` rather than `engine/sandbox/render` (`EditorRender`).
6. **Hardcoded `8192` overlay entity-ID collision**: `SceneOverlayRegistry` hardcodes `nextIndex = 8192`, colliding with `RenderSceneBridge` as soon as a scene exceeds 8,192 render entities (while `CpuSceneStore` indexes a dense vector by `entity.index`, prohibiting naive high-bit tags).

## What Changes

- **Tighten CMake & Asset Boundaries**:
  - Move the five pure-CPU scene settings validator translation units (`SceneViewSettings.cpp`, `SceneGi.cpp`, `SceneTsaa.cpp`, `SceneBloom.cpp`, `ScenePostProcessSettings.cpp`) into `Aurora.ResourceData.Static` so `Aurora.Assets.Static` drops `Aurora.Core.Static` and links only `Aurora.ResourceData.Static`, `Aurora.RHI.Data.Static`, `Framework`, and `Core`.
  - Switch `JoltPhysics.Render.Static` (`plugins/jolt/render/CMakeLists.txt`) from `Aurora.Adaptor.Static` to `Aurora.Assets.Static`.
- **Dynamic Cross-DLL `RenderContributorRegistry`**:
  - Add cross-DLL `Singleton<RenderContributorRegistry>` (`<aurora/adaptor/renderer/RenderContributorRegistry.h>`) to allocate stable per-key `RenderFeatureId` indices starting at `BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR` (`16`) with monotonically increasing generations across module restarts.
  - Remove hardcoded plugin indices (`PARTICLE`, `WEATHER`, `TERRAIN`, `VEGETATION`) from `BuiltinRenderFeatureIndex` and migrate `Weather.Render`, `Particle.Render`, `Terrain.AuroraRender`, `Vegetation.AuroraRender`, and their tests.
- **Shared `RenderHostDriver` & Unified `ISceneProducer`**:
  - Extract `RenderHostDriver` (`<aurora/adaptor/renderer/RenderHostDriver.h>`) unifying sanitized delta accumulation, sequence/packet creation, optional in-flight pacing, development shader cache lifecycle, light-input extraction, `SceneExtensionRetirementQueue` draining, and `SceneRenderExtensionSourceRegistry` dispatch; adopt it in both `AuroraModule` and `EditorRenderer` (retiring `EditorFramePacer.h`).
  - Unify `ILauncherSceneSource` / `ILauncherSceneSession` and `IRuntimeSceneSource` into `<aurora/adaptor/renderer/ISceneProducer.h>` (`ISceneProducer`, `SceneProducerContext`, `SceneProducerRegistration`, `ISceneProducerHost`).
- **Split `RenderSceneBridge` & `SceneAssetSource` + Single Shared Editor `SceneAssetSource`**:
  - Split `RenderSceneBridge.cpp` into `RenderSceneBridgeImpl.h`, `RenderSceneBridge.cpp`, and `RenderSceneBridgeActorEval.cpp`.
  - Split `SceneAssetSource.cpp` into `SceneAssetSourceImpl.h`, `SceneAssetSource.cpp`, `SceneMeshConversion.cpp`, and `SceneMaterialResolver.cpp`.
  - Share a single `SceneAssetSource` between `EditorRenderer`'s main viewport bridge and `EditorPreviewSessions`.
- **Relocate Editor UI & Picking Snapshots to `EditorRender` + Fix Overlay Entity-ID Collisions**:
  - Move `UiRenderFeature.{h,cpp}` from `engine/aurora/adaptor` to `engine/sandbox/render` (`EditorRender`) under `sky::editor`.
  - Replace runtime geometry snapshot state inside `RenderSceneBridge` with a lightweight zero-cost-when-null `ISceneBridgeObserver` hook, and relocate `SceneGeometrySnapshot`, `SceneGeometryInstance`, `SupportsSceneHighlight`, and incremental diffing into `EditorSceneGeometryTracker` under `engine/sandbox/render`.
  - Introduce `SceneEntityIdAllocator` (`<aurora/adaptor/renderer/SceneEntityIdAllocator.h>`) shared between `RenderSceneBridge` and `SceneOverlayRegistry` per `SceneId`, eliminating the hardcoded `8192` ceiling while preserving dense `[0, N)` indices for `CpuSceneStore`.

## Capabilities

### Modified Capabilities
- `aurora-renderer`: Tighten `Aurora.Assets.Static` / `JoltPhysics.Render.Static` boundaries, replace hardcoded plugin feature slots with `RenderContributorRegistry`, unify runtime/editor host driving via `RenderHostDriver` and `ISceneProducer`, relocate editor UI/picking snapshots to `EditorRender`, and enforce collision-free shared entity-ID allocation between `RenderSceneBridge` and `SceneOverlayRegistry`.

## Impact

- **Engine modules**: `engine/aurora/core`, `engine/aurora/adaptor`, `engine/sandbox/render`, `engine/sandbox/test`, `engine/weather/adaptor/render`, `engine/particle/adaptor/render`.
- **Plugins**: `plugins/jolt/render`, `plugins/terrain/adaptor`, `plugins/vegetation/adaptor`.
- **Tests**: `Aurora.AdaptorTest`, `Aurora.CoreTest`, `Aurora.Renderer.GpuSubmissionTest`, `EditorRenderTest`, `EditorShellTest`, `JoltTest`, `Weather.RenderAdaptorTest`, `Weather.ModuleTest`, `Particle.RenderTest`, `TerrainAdaptorTest`, `Terrain.ModuleTest`, `VegetationAdaptorTest`, `Vegetation.ModuleTest`, `NavigationEditorTest`.
