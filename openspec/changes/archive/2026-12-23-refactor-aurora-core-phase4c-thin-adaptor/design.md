# Design: Phase 4C — Thin Aurora.Adaptor, Editor Render Separation & Clean Boundaries

## 1. CMake & Asset Link Boundary Tightening

### `Aurora.ResourceData.Static` & `Aurora.Assets.Static`
- `engine/aurora/core/CMakeLists.txt`: Move the five pure-CPU settings validator translation units (`src/renderer/SceneViewSettings.cpp`, `src/renderer/SceneGi.cpp`, `src/renderer/SceneTsaa.cpp`, `src/renderer/SceneBloom.cpp`, `src/renderer/ScenePostProcessSettings.cpp`) into `Aurora.ResourceData.Static` (alongside `src/resource/Skin.cpp`), removing them from `Aurora.Core.Static`'s `SRC_FILES` to preserve single-owner source compilation. `Aurora.ResourceData.Static` links `Core` and `Aurora.Renderer.Interface`.
- `engine/aurora/adaptor/CMakeLists.txt`: `Aurora.Assets.Static` drops `Aurora.Core.Static` and links only `Aurora.ResourceData.Static`, `Aurora.RHI.Data.Static`, `Framework`, and `Core`.
- `plugins/jolt/render/CMakeLists.txt`: `JoltPhysics.Render.Static` links `Physics`, `Framework`, and `Aurora.Assets.Static` instead of `Aurora.Adaptor.Static`.

## 2. Dynamic Cross-DLL `RenderContributorRegistry`

- Header: `engine/aurora/adaptor/include/aurora/adaptor/renderer/RenderContributorRegistry.h`.
- Inherits `sky::Singleton<RenderContributorRegistry>` (backed by `Environment`, unique across DLL boundaries).
- `BuiltinRenderFeatureIndex` retains only host-reserved constants:
  - `RUNTIME_SCENE = 0`
  - `EDITOR_UI = 0`
  - `EDITOR_SCENE = 1`
  - `FIRST_DYNAMIC_CONTRIBUTOR = 16`
- `RenderContributorRegistry::AcquireFeatureId(std::string_view key)`:
  - Rejects empty keys (returns invalid `RenderFeatureId{}`).
  - Under `std::mutex`, maps `key` to `{index, generation}`: first acquisition allocates `nextIndex++` (`>= 16`) with `generation = 1`; repeat acquisitions for the same key (e.g., module shutdown + restart) keep the same `index` and increment `generation` monotonically (failing with `{}` on `UINT32_MAX` overflow).
- `WeatherRenderModule` (`"aurora.weather"`), `ParticleRenderModule` (`"aurora.particle"`), `TerrainAuroraRenderModule` (`"aurora.terrain"`), and `VegetationAuroraRenderModule` (`"aurora.vegetation"`) acquire their `RenderFeatureId` dynamically from `RenderContributorRegistry::Get()`.

## 3. Shared `RenderHostDriver` & Unified `ISceneProducer`

### `RenderHostDriver`
- Public header `<aurora/adaptor/renderer/RenderHostDriver.h>`, implementation `engine/aurora/adaptor/src/renderer/RenderHostDriver.cpp`.
- Encapsulates shared host producer mechanics for both `AuroraModule` and `EditorRenderer`:
  - `EnsureDevelopmentShaderCache(const ShaderCacheHostConfig &)` / `ShutdownDevelopmentShaderCache(const char *tag)`: single owner of local DDC activation and shutdown summary logging.
  - `AccumulateDelta(float delta)`: finite positive clamping with overflow protection against `float::max`, invoked before backpressure/pacing early returns so simulation time never drifts.
  - `CreateFramePacket()`: allocates a sequenced `FramePacket` with monotonically increasing `sequence`, updated `timeSeconds`, consumed `deltaSeconds`, and zeroed `pendingDeltaSeconds`.
  - `SetMaxInFlightPackets(uint32_t limit)` / `CanBuildPacket()` / `TrySubmit(IRenderer &, std::unique_ptr<FramePacket> &)` / `ObserveEvent(const RendererEvent &)`: optional bounded in-flight pacing (`0` for launcher direct backpressure, `2` for editor pacing, replacing `EditorFramePacer.h`).
  - `BeginLightInputExtraction(double timeSeconds)`: acquires `ISceneLightInputProvider` extraction scope when registered.
  - `AppendSceneExtensions(FramePacket &, RenderFeatureId sceneFeature, uint64_t hostEpoch, RendererInfo, const std::shared_ptr<ISceneResourceSource> &, std::span<const SceneExtensionSourceView>, const ShaderResources &)`: always drains `SceneExtensionRetirementQueue::Get()->Drain(sceneFeature, ...)` and appends `RetireSceneExtension`, then dispatches `SceneRenderExtensionSourceRegistry::Get()->Append(...)` when non-empty.
  - `Reset()`: clears sequence, timing, and in-flight tracking on renderer stop/shutdown.

### Unified `ISceneProducer`
- Public header `<aurora/adaptor/renderer/ISceneProducer.h>` replaces both `ILauncherSceneSource.h` and `IRuntimeSceneSource.h`.
- Defines:
  - `SceneProducerContext { SceneId scene; ViewId mainView; ViewportId output; Extent2D extent; RendererInfo renderer; }`
  - `ISceneProducer` (`Append(FramePacket &, const SceneProducerContext &)` and default no-op `OnRendererEvent(const RendererEvent &)`)
  - `SceneProducerRegistration { Uuid host; uint64_t generation = 0; }`
  - `ISceneProducerHost` (`RegisterSceneProducer`, `UnregisterSceneProducer`)
- `AuroraModule` implements `ISceneProducerHost` (published via `Interface<ISceneProducerHost>`) and falls back to `Interface<ISceneProducer>` (when no explicit session is registered) before auto-binding `IGameWorld`'s default world via `DefaultWorldProducer : public ISceneProducer`.

## 4. Decomposition of `RenderSceneBridge` & `SceneAssetSource` + Shared Editor Source

### `RenderSceneBridge` Split (`engine/aurora/adaptor/src/renderer/`)
- `RenderSceneBridgeImpl.h`: private `RenderSceneBridge::Impl` definition and shared helpers (included with `""`).
- `RenderSceneBridge.cpp`: public API, World/event binding, slot/entity upsert & retirement, `Append` full/incremental sync orchestration, `Camera`, `OnEvent`.
- `RenderSceneBridgeActorEval.cpp`: `ResolveSkeletal`, `EvaluateActor` (static, skeletal, LODGroup, instanced, lights), `EvaluateEnvironment`.

### `SceneAssetSource` Split (`engine/aurora/adaptor/src/renderer/`)
- `SceneAssetSourceImpl.h`: private `SceneAssetSource` class definition and helpers (included with `""`).
- `SceneAssetSource.cpp`: factory entry points (`CreateSceneAssetSource`), `Refresh`, `Load`, `ResolveImage`, LRU eviction and CPU byte accounting (`EvictOldest`, `PruneUnusedMeshPayloads`, `VisitPayloads`, `MeasurePayloads`, `ReserveMesh`, `ReservePayload`, `PruneAssets`).
- `SceneMeshConversion.cpp`: `ConvertSceneMesh`, `ResolveGeometry`, `ResolveSkeletal`.
- `SceneMaterialResolver.cpp`: `ResolveMaterialData`, `ResolveTechniqueVariant`, `BindMaterialParameters`, `PollProgram`, `MaterialPayload`, `TypedProperty`, `LayoutFingerprint`.

### Single Shared Editor `SceneAssetSource`
- `EditorRenderer::Init()` creates one `sceneResources = CreateSceneAssetSource(shaderResources, {}, {}, SceneMaterialCompilation::Asynchronous)` and passes the same shared instance to both `sceneBridge` and `EditorPreviewSessions`.

## 5. Editor Render Separation & Collision-Free Overlay Entity Allocation

### Relocate `UiRenderFeature` to `EditorRender`
- Move `UiRenderFeature.h` and `UiRenderFeature.cpp` to `engine/sandbox/render/include/editor/render/UiRenderFeature.h` and `engine/sandbox/render/src/UiRenderFeature.cpp` under `namespace sky::editor`.
- Move the clip/coordinate unit test from `RendererHostTest.cpp` to `engine/sandbox/test/UiSnapshotProducerTest.cpp`.
- Update `EditorRender` consumers and `Aurora.Renderer.GpuSubmissionTest` (which already links `EditorRender`).

### Relocate Picking Geometry Snapshots to `EditorSceneGeometryTracker`
- `RenderSceneBridge.h` defines a minimal zero-cost-when-null `ISceneBridgeObserver` receiving `SceneActorGeometryRecord` callbacks during full/incremental sync, plus `LiveEntities(std::span<const Uuid> actors)` returning `{RenderEntityRef, component, part}` triples.
- All editor-only snapshot state (`SceneGeometryState`, `SceneGeometryInstance`, `SceneGeometrySnapshot`, `SupportsSceneHighlight`, `DiffGeometryInstance`, incremental snapshot versioning, and static-opaque highlight filtering) moves to `engine/sandbox/render/include/editor/render/EditorSceneGeometryTracker.h` and `src/EditorSceneGeometryTracker.cpp` (`sky::editor::EditorSceneGeometryTracker : public aurora::ISceneBridgeObserver`).
- `EditorRenderer`, `EditorPreviewSessions`, and `CpuViewportPicker` consume `EditorSceneGeometryTracker` / `sky::editor::SceneGeometrySnapshot`. Runtime `AuroraModule` attaches no observer and pays zero snapshot overhead.

### Collision-Free `SceneEntityIdAllocator`
- `CpuSceneStore` indexes a dense `std::vector<RenderEntitySlot> entitySlots` by `entity.index`, so overlay IDs must stay dense rather than using sparse high-bit offsets.
- Add `SceneEntityIdAllocator` (`<aurora/adaptor/renderer/SceneEntityIdAllocator.h>`): allocates unique dense `RenderEntityId{index, generation}` starting from `0` with free-list reuse only after `Release(id)` (incrementing generation).
- `RenderSceneBridge` accepts an optional `std::shared_ptr<SceneEntityIdAllocator>` (defaulting to a private allocator) and maps `entity.index -> localSlot` via an unordered map so external overlay allocations never bloat `slots`.
- `EditorRenderer` creates one shared `std::shared_ptr<SceneEntityIdAllocator>` for its editor scene, passing it to both `sceneBridge` and `SceneOverlayRegistry::Append(...)`.
- `SceneOverlayRegistry` drops the hardcoded `uint32_t nextIndex = 8192` and allocates per-scene overlay entity indices from the supplied `SceneEntityIdAllocator` (falling back to a private allocator if none is passed), retaining each overlay's allocated index until the scene resets or the renderer stops.
