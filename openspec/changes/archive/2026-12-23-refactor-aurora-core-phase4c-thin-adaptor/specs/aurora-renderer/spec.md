# aurora-renderer Specification (Phase 4C Delta)

## MODIFIED Requirements

### Requirement: Aurora Foundation Layering & Split Persistent/Runtime Metadata Ownership

Aurora SHALL reside strictly as an engine foundation under `engine/aurora` (never `plugins/aurora`) with strict one-way target boundaries verified at CMake configure time: `Aurora.Renderer.Interface` (headers only, linking no implementations), `Aurora.ResourceData.Static` (pure CPU resource data and scene view/post-process settings validators — zero runtime/RHI backend dependencies), `Aurora.Core.Static` (foundation renderer, coordinator, FrameGraph, resources, `GlobalVariantLayout`, and `ShaderVariantAssembler` — zero `Framework`, `Pipeline`, `Animation`, or plugin dependencies), `Aurora.Pipeline.Static` (scene passes, lighting, GI, TSAA, bloom, transparent/refraction — zero `Framework` or `Adaptor` dependencies), `Aurora.Assets.Static` (sole compilation owner of persistent asset/component schemas, codecs, pure material definitions, and handlers — linking only `Aurora.ResourceData.Static`, `Aurora.RHI.Data.Static`, `Framework`, and `Core` with zero `Aurora.Core.Static`, `Adaptor`, `Pipeline`, `Cook`, `Editor`, or concrete RHI backend dependencies), `Aurora.Adaptor.Static` (`RendererHost`, `RenderHostDriver`, `ISceneProducer`, `RenderContributorRegistry`, `SceneEntityIdAllocator`, `RenderSceneBridge`, `RenderSceneProxy`, `SceneAssetSource`, and World components — non-`IModule`, zero `Runtime` or editor UI/picking snapshot ownership), `ShaderCookTool` (linking `Aurora.ShaderCompiler.Static`, `Aurora.Core.Static`, and `Core` with zero `Aurora.Pipeline.Static` dependency), `Aurora.Cook` (`AuroraCook.Static`, `AuroraProcedural.Static`), and `Aurora.Render.Editor` (editor views, domain edit policy, and `Aurora.Editor.Mcp.Static` — zero `EditorShell` dependency). Plugin render adaptors (`Terrain.Adaptor`, `Vegetation.Adaptor`) SHALL NOT link `Aurora.ShaderCompiler.Static` or `Aurora.Pipeline.Static` directly when consuming only core/adaptor render contracts, and `JoltPhysics.Render.Static` SHALL link `Aurora.Assets.Static` rather than `Aurora.Adaptor.Static`. Reflection SHALL have two distinct non-idempotent single-registration owners without `Once`/`once_flag` guards: `Aurora.Metadata` registering persistent asset/data schemas and handlers for offline Cook and runtime, and `Aurora.Render` registering runtime component metadata, creators, and the process-wide `IRendererProvider` session (while defining DLL code remains process-resident).

#### Scenario: Offline World cook, Jolt collision conversion, and ShaderCookTool execute without heavy runtime links

- **WHEN** `AssetTool` loads `Content.Builder.Module`, `Aurora.Metadata`, and `Aurora.Cook`, `JoltPhysics.Render.Static` converts Aurora meshes for physics, or `ShaderCookTool` cooks shaders offline
- **THEN** persistent component schemas, asset codecs, and pure scene settings validators resolve from `Aurora.Assets.Static` / `Aurora.ResourceData.Static` without pulling `Aurora.Core.Static` into `Aurora.Assets.Static` or pulling `Aurora.Adaptor.Static` into `JoltPhysics.Render.Static`

#### Scenario: Duplicate reflection owner or forbidden layering dependency is rejected

- **WHEN** a second module attempts to register an Aurora type UUID/name, or `Aurora.Core.Static`, `Aurora.Assets.Static`, `JoltPhysics.Render.Static`, `ShaderCookTool`, `Terrain.Adaptor`, or `Vegetation.Adaptor` introduces a forbidden link dependency
- **THEN** strict reflection registration fails on the duplicate owner and CMake target/source-ownership verification rejects the boundary violation

## ADDED Requirements

### Requirement: Dynamic cross-DLL RenderContributorRegistry

Aurora SHALL allocate external render contributor `RenderFeatureId` slots dynamically via a cross-DLL `Singleton<RenderContributorRegistry>` starting at `BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR`, reserving `BuiltinRenderFeatureIndex` exclusively for built-in host scene/UI slots without hardcoding plugin indices (`PARTICLE`, `WEATHER`, `TERRAIN`, `VEGETATION`).

#### Scenario: External render modules acquire collision-free dynamic feature IDs with monotonic restart generations

- **WHEN** `Weather.Render`, `Particle.Render`, `Terrain.AuroraRender`, and `Vegetation.AuroraRender` initialize across DLL boundaries and a module shuts down and re-initializes
- **THEN** each contributor receives a distinct index `>= BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR` on first acquisition
- **AND** re-acquiring the same contributor key preserves its slot index while strictly incrementing `generation` so `IRenderer` retirement semantics stay valid.

### Requirement: Shared RenderHostDriver and unified ISceneProducer

`Aurora.Adaptor.Static` SHALL provide `RenderHostDriver` to unify frame packet timing (sanitized delta clamping/accumulation without drift under backpressure), monotonic sequence allocation, optional in-flight packet pacing, development shader cache lifecycle, scene light-input extraction, per-scene `SceneExtensionRetirementQueue` draining, and `SceneRenderExtensionSourceRegistry` dispatch across both runtime (`AuroraModule`) and editor (`EditorRenderer`) hosts. Runtime scene production SHALL expose a single unified `ISceneProducer` / `ISceneProducerHost` contract (`SceneProducerContext` carrying `SceneId`, `ViewId`, `ViewportId`, `Extent2D`, and `RendererInfo`) instead of parallel `ILauncherSceneSession` and `IRuntimeSceneSource` interfaces.

#### Scenario: Runtime and editor hosts drive packets, shader cache, and extension retirements through RenderHostDriver

- **WHEN** `AuroraModule` or `EditorRenderer` ticks across backpressure (`BUSY`), processes `FrameCompleted` receipts, and drains queued extension retirements
- **THEN** sanitized delta time accumulates losslessly without drift, retirements for the host's scene feature are drained into `FramePacket::featureCommands` without dropping sibling scenes' retirements, and explicit `RegisterSceneProducer` sessions take priority over `Interface<ISceneProducer>` and default `IGameWorld` producers.

### Requirement: Editor-owned UiRenderFeature, EditorSceneGeometryTracker, shared SceneAssetSource, and collision-free SceneOverlayRegistry

Editor-only rendering facilities (`UiRenderFeature` and CPU picking/highlight `EditorSceneGeometryTracker` / `SceneGeometrySnapshot`) SHALL reside in `engine/sandbox/render` (`EditorRender`) rather than runtime `Aurora.Adaptor.Static`. `EditorRenderer` SHALL share a single `SceneAssetSource` across its main viewport and `EditorPreviewSessions`. `RenderSceneBridge` and `SceneOverlayRegistry` SHALL share a dense `SceneEntityIdAllocator` per `SceneId` instead of reserving a hardcoded `8192` index boundary.

#### Scenario: Large scene (>8192 entities) and scene overlays coexist with zero entity-ID collision

- **WHEN** a scene bridged by `RenderSceneBridge` contains more than 8,192 live render entities alongside one or more `SceneOverlayRegistry` overlays sharing the scene's `SceneEntityIdAllocator`, and all emitted commands are applied to `CpuSceneStore`
- **THEN** every bridge entity and overlay entity receives a unique dense `RenderEntityId` with zero collisions and zero `STALE_HANDLE` skips in `CpuSceneStore`
- **AND** `RenderSceneBridge` runs with zero geometry-snapshot allocation when no `ISceneBridgeObserver` is attached, while `EditorSceneGeometryTracker` maintains incremental picking snapshots and static-opaque highlight filtering inside `EditorRender`.
