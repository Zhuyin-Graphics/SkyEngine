# aurora-renderer Specification

## Purpose

Define SkyEngine's Aurora foundation renderer architecture (`engine/aurora/{core,pipeline,adaptor,runtime,cook,editor}` and `assets/shaders/`, with zero `plugins/aurora` business plugin), split persistent/runtime reflection ownership, coordinator/worker Render ECS and one-way `RenderSceneBridge`, Animation-decoupled skeletal rendering (`ISkeletalRigSource`/`ISkeletalPoseSource`), ordered scene render stages with `ISceneRenderExtension` (lighting, shadows, GI, TSAA, Bloom, Refraction, and analytic Weather medium integration), and versioned runtime/cooked mesh, material, texture, LOD, and skin resources.
## Requirements
### Requirement: Aurora Foundation Layering & Split Persistent/Runtime Metadata Ownership

Aurora SHALL reside strictly as an engine foundation under `engine/aurora` (never `plugins/aurora`) with strict one-way target boundaries verified at CMake configure time:
- **L0**: `Aurora.Renderer.Interface` (headers only, linking no implementations) and `Aurora.ResourceData.Static` (pure CPU resource data, `MeshGeometryData`/`MeshBuilder`, `MaterialSchema`/`MaterialSet2Layout`, `Skin`, `LodGroup`, and scene view/post-process settings validators — zero runtime/RHI backend/`Framework` dependencies).
- **L2**: `Aurora.Core.Static` (foundation renderer, unified event-driven `FrameOrchestrator`, `RenderThreadSystem`, `RenderResourceManager`, `RenderResourceHost` + thin OOP/RAII proxies, `RenderContributorRegistry`, `SceneExtensionRetirementQueue`, `ShaderCacheHost`, `RendererHost`, `SceneEntityIdAllocator`, `GlobalVariantLayout`, and `ShaderVariantAssembler` — zero `Framework`, `Pipeline`, `Animation`, or plugin dependencies).
- **L3**: `Aurora.Pipeline.Static` (11-stage `SceneRenderPipeline`, `SceneBlackboard`, `GpuOcclusionSystem`, `MaterialBindingCache`, `SceneDynamicBatchUploader` — zero `Framework` or `Adaptor` dependencies). Pure external render features (`TerrainRenderFeature`, `VegetationRenderFeature`, `ParticleRenderFeature`, `Weather.Render`, `UiRenderFeature`) SHALL stop at L2/L3 and SHALL NOT link `Aurora.Adaptor.Static` or `Framework`.
- **L4**: `Aurora.Assets.Static` (sole compilation owner of persistent asset/component schemas, codecs, pure material definitions, and handlers — linking only `Aurora.ResourceData.Static`, `Aurora.RHI.Data.Static`, `Framework`, and `Core` with zero `Aurora.Core.Static`, `Adaptor`, `Pipeline`, `Cook`, `Editor`, or concrete RHI backend dependencies), `Aurora.WorldBridge.Interface` (headers-only 3-interface target exporting `ISceneRenderExtensionSource`, `ISceneLightInputProvider`, and `SceneRenderExtensionSourceRegistry` for plugin `*RenderSource` World collectors without pulling `Aurora.Adaptor.Static`), `Aurora.Adaptor.Static` (App-host-only `Framework` bridge: single shared `AssetResourceFeeder`, `RenderSceneBridge`, `RenderSceneProxy`, `RenderHostDriver`, `ISceneProducer`, and World components — zero `Runtime` or editor UI/picking snapshot ownership), `ShaderCookTool` (linking `Aurora.ShaderCompiler.Static`, `Aurora.Core.Static`, and `Core` with zero `Aurora.Pipeline.Static` dependency), `Aurora.Cook` (`AuroraCook.Static`, `AuroraProcedural.Static`), and `Aurora.Render.Editor` (editor views, domain edit policy, and `Aurora.Editor.Mcp.Static` — zero `EditorShell` dependency).
- Legacy `AuroraTerrainRenderAdaptor` and `AuroraVegetationRenderAdaptor` SHALL be removed, and `JoltPhysics.Render.Static` SHALL link `Aurora.Assets.Static` rather than `Aurora.Adaptor.Static`. Reflection SHALL maintain two distinct non-idempotent single-registration owners without `Once`/`once_flag` guards: `Aurora.Metadata` registering persistent asset/data schemas and handlers, and `Aurora.Render` registering runtime component metadata, creators, and the process-wide `IRendererProvider` session.

#### Scenario: Pure external render features and offline tools build without linking Aurora.Adaptor.Static or Framework

- **WHEN** CMake configures and builds `Aurora.Core.Static`, `Aurora.Pipeline.Static`, `Aurora.Assets.Static`, `Weather.Render`, `Particle.Render`, `Terrain.AuroraRender`, `Vegetation.AuroraRender`, `JoltPhysics.Render.Static`, and `ShaderCookTool`
- **THEN** all L0/L2/L3 targets and pure render features link zero `Framework` and zero `Aurora.Adaptor.Static`, World-reading plugin `*RenderSource` bridges link only `Aurora.WorldBridge.Interface` + `Framework`, and CMake target/source-ownership verification passes with zero boundary violations

#### Scenario: Duplicate reflection owner or forbidden layering dependency is rejected

- **WHEN** a second module attempts to register an Aurora type UUID/name, or an L0/L2/L3 target or pure render feature introduces a forbidden dependency on `Framework` or `Aurora.Adaptor.Static`
- **THEN** strict reflection registration fails on the duplicate owner and CMake target/source-ownership verification rejects the boundary violation

### Requirement: Render ECS, Coordinator/Worker Pipeline & One-Way RenderSceneBridge

Hosts SHALL obtain the single shared `IRenderer` per process via `IRendererProvider` / `RendererHost` (in L2), interacting through owned sequenced `FramePacket`s (`TrySubmit` auto-draining `RenderResourceHost::DrainPendingOps()` and returning `Accepted`/`Busy`/`Rejected` without mutating or losing commands on `Busy`). The dedicated coordinator thread SHALL own persistent Render ECS state (`RenderSceneStore`) with generation-qualified `Scene`/`Entity`/`View`/`Viewport` IDs and compact 8B resource handles (`MeshResHandle`, `MaterialInstanceResHandle`), applying incremental component-level deltas before opening `BeginPrepareReadScope()` for single-pass lock-free parallel `ScenePrepareScheduler` execution on `RenderFramePool` (`ResolveDefaultRendererWorkers` defaults + `--aurora-prepare-workers`/`--aurora-encode-workers`/`--aurora-transient-aliasing` CLI overrides, zero-polling wakeup backpressure, and `FrameCompleted` CPU/GPU/memory `FrameGraphTelemetry` with runtime `SetGpuProfilingEnabled`/`SetTransientAliasingMode`). L4 `AssetResourceFeeder` SHALL replace `SceneAssetSource`'s parallel caches as a single shared instance across the main viewport, all `EditorPreviewSessions`, Particle, and Navigation, caching L2 thin OOP proxies (`RenderMesh`/`RenderTexture`/`RenderMaterial`/`RenderMaterialInstance`) by `(AssetUuid, usage)` with true per-asset `asset->GetRevision()` tracking and targeted single-UUID `AssetWatch` hot-reload (`ResourceHotReloadOp` keeping logical handles stable and invalidating only the changed UUID and its dependent `MaterialInstance`s without clearing untouched caches or copying 64 MiB `ResourceCpuReady` payloads into `FramePacket`). `SceneExtensionRetirementQueue` (in L2) SHALL selectively drain retirements per target `RenderFeatureId` without dropping sibling scene retirements. `RenderSceneBridge` SHALL one-way sync `StaticMeshComponent`, `SkeletalMeshComponent`, `InstancedStaticMeshComponent`, `LodGroupComponent` (unified with `MeshAssetData::extraLods` into a single entity `LodChain`), `CameraComponent`, `DirectLightComponent`/`PointLightComponent`/`SpotLightComponent`, and `EnvironmentComponent` incrementally without write-back, marking `UpdateView`/view/post-process snapshots dirty-only, recycling `SceneOverlayRegistry` entity IDs back to shared `SceneEntityIdAllocator` on destruction, and owning `EditorPreviewSessions` studio props as persistent preview-World actors without per-frame `extraActors` full-world resync.

#### Scenario: Single-UUID hot-reload, cross-viewport shared AssetResourceFeeder, and incremental bridge preserve untouched caches

- **WHEN** Main and multiple `EditorPreviewSessions` share one `AssetResourceFeeder`, one bridged static-mesh Actor updates its transform, one texture/material asset republishes via `AssetWatch`, and an overlay entity is created and destroyed
- **THEN** shared assets upload once with refcounted L2 proxy lifecycles (no duplicate uploads or premature cross-viewport release), `RenderSceneBridge` emits only `SetRenderTransform` (zero `extraActors` full-world resync), hot-reload updates only the changed UUID and dependent `MaterialInstance`s while keeping logical handles stable, and destroyed overlay entity IDs recycle cleanly in `SceneEntityIdAllocator`

#### Scenario: Multi-camera same-scene rendering and UI offscreen composition share one Frame RDG

- **WHEN** two independent `View`s observe the same `Scene` at different extents/cameras and a main window UI snapshot samples both offscreen `ViewOutput`s
- **THEN** `ScenePrepareScheduler` prepares each view via single-pass lock-free reads, `FrameComposer` composes scene passes and UI sampling in one pure-handle `FrozenFrameGraph` submitted to `IRenderBackend`, and unavailable/zero-extent windows skip acquire without blocking offscreen or upload work

### Requirement: Zero-Dependency Skeletal Rendering via ISkeletalRigSource & ISkeletalPoseSource

Aurora SHALL NOT define `Skeleton` or `Bone` types, SHALL NOT create `aurora/animation`, and SHALL maintain zero dependency on `Animation` across `Aurora.Core.Static`, `Aurora.Assets.Static`, `Aurora.Adaptor.Static`, `Aurora.Metadata`, and `Aurora.Render`. `Aurora.Renderer.Interface` SHALL define consumer-owned `ISkeletalRigSource` and `ISkeletalPoseSource` (implemented by `Animation.World`), while `SkeletonAssetData` and `IAnimationSkeletonSource` service lifecycle belong exclusively to `Animation.Assets.Static` / `Animation.GraphAssets` / `Animation.World` (`Aurora.Render` neither publishes nor withdraws skeleton services). `Mesh` SHALL hold geometry and `JOINTS`/`WEIGHTS` (`<= 4` influences) without `Skeleton`/`Skin` references, `Skin` (`AuroraSkin`) SHALL hold immutable inverse-bind slots mapped to target bones at instance binding time, and `SceneRenderFeature` / `SceneTsaaRenderer` SHALL deduplicate per-frame GPU bone palette uploads across opaque, shadow, TSAA motion, and overlay-depth passes.

#### Scenario: Multi-instance shared mesh with distinct Skins and deduplicated palette uploads

- **WHEN** two skinned entities share one `Mesh` asset with different `Skin` bindings or poses across opaque, directional shadow, and TSAA motion passes
- **THEN** `RenderSceneBridge` reads validated poses through `ISkeletalPoseSource` (with zero Aurora -> Animation link), each entity retains isolated per-instance palettes and dynamic bounds without mutating shared `Mesh`/`Skin` data, and identical `RenderSkinningData*` palettes upload once per frame across all consuming passes

#### Scenario: Renderer initialization and shutdown remain independent of Animation.World

- **WHEN** `Aurora.Render` initializes, fails, retries, or shuts down while `Animation.World` is absent or independently active
- **THEN** `Aurora.Render` publishes and withdraws only its own renderer provider and never creates, alters, or withdraws `IAnimationSkeletonSource`

### Requirement: Ordered Scene Render Stages, Lighting, GI, TSAA, Bloom, Refraction & Extensions

`SceneRenderFeature` SHALL compose scene rendering from explicit tag-matched material techniques (`opaque`, `shadow`, and back-to-front `SceneTransparentRenderer` with HDR `RGBA16_SFLOAT` `SceneCopyPass` snapshots for refractive materials, never substituting implicit shaders), bounded direct lights and off-frustum-preserving D32 directional shadow maps, linear HDR color, and deterministic `(order, name)` `ISceneRenderExtension` stages registered via `SceneRenderExtensionSourceRegistry` (`LoadOp::LOAD` preservation on shared color/depth/temporal-response attachments, explicit `RequiresSampledDepth`, `SceneTemporalResponse`, pre-TSAA read-only `MeasureSceneColor` metering, and renderer-owned analytic `SceneHeightFog` / `SceneMediumLightingResources` per-view medium contracts with zero Weather plugin coupling). `SceneRenderFeature` SHALL cache per-shader material reflection slices, hoist pass-invariant binding groups, enable its per-draw Set-3 fast path whenever all declared Set-3 resources are active and match known batch layouts (falling back only when truly inactive Set-3 declarations exist), omit empty unused `SHADOWS`/`IBL` pipeline variant permutations, replace zero-draw clears with `ClearImagePass`, and support opt-in HDR features configured through reflected `EnvironmentComponent` / `SceneViewSettings`:
- **Dynamic Diffuse GI** (`SceneGiRenderer`/`SceneVctRenderer`): software triangle-visibility probe field, incremental VCT, and VCT-driven probe cache using unit-independent world-space transport, incremental BVH/GPU geometry uploads, single-pass 2-RT MRT probe integration, and accepted-only per-view history.
- **Native-Resolution TSAA** (`SceneTsaaRenderer`): unjittered-grid HDR reconstruction with deterministic jitter, rigid/skinned motion matched by full `(entity.index, entity.generation, subMesh)` identity (including multi-subMesh entities) against the selected accepted parent, pre-exposure scaling, disocclusion/reactive masks, single-pass 2-RT MRT resolve, unsharpened history storage, `REJECTION_REASON` diagnostics + bounded `CollectImageStatistics`, and unjittered picking/editor selection overlays (`SceneHighlightRenderer`) excluded from history.
- **HDR Bloom & Tone Mapping** (`SceneBloomRenderer` / `BloomPass`, exposure modes, tone mapping) and physical atmosphere/sky/cloud-LUT `SceneEnvironmentRenderer` (with reduced-resolution 2-RT MRT volumetric transmittance/scattering).

#### Scenario: Ordered post-opaque extensions, refraction, GI, TSAA, and Bloom compose coherently in HDR

- **WHEN** an HDR `View` enables directional shadows, software GI, TSAA, Bloom, refractive transparent meshes, multi-subMesh entities, and multiple `ISceneRenderExtension`s (including weather medium fog and particles)
- **THEN** extensions execute in ascending `(order, name)` after opaque with `LoadOp::LOAD` and sampled depth as declared, refractive draws sample the clamped `RGBA16_SFLOAT` scene-color copy, `MeasureSceneColor` meters final pre-TSAA HDR without write access, TSAA tracks and resolves every subMesh of multi-subMesh entities distinctly prior to Bloom/exposure/tone mapping, Set-3 fast path activates for standard scene shaders, and selection silhouettes render outside temporal history

#### Scenario: Invalid settings or rejected submissions preserve accepted GI/TSAA history

- **WHEN** a frame requests TSAA/Bloom/Refraction without HDR, supplies out-of-range/END enum values, attempts a destructive write to shared stage attachments, or fails submission before `OnFrameSubmitted`
- **THEN** validation rejects the frame explicitly before mutating accepted GI/TSAA history, jitter phase, or previous valid settings

### Requirement: Aurora Runtime Resources, Versioned Assets & Offline Aurora.Cook Pipeline

`Aurora.Core.Static` SHALL provide `RenderResource` wrappers (`StaticBuffer`, `DynamicBuffer` lock-stepped to in-flight frames, `TransientBuffer`, typed `VertexBuffer`/`IndexBuffer`/`UniformBuffer`/`StorageBuffer`, `FrameStagingBuffer`, GPU-only `Texture2D`/`Texture2DArray`/`Texture3D`/`TextureCube`/`TextureAtlas` delegating staging/UMA upload to RHI `Queue`), pure-wrapper `RenderGeometry` (owning `unique_ptr` streams and local `BoundingBoxSphere`), `Mesh` (`SubMesh` + delta `BlendShape`), `LodGroup` (screen-size threshold selection without `Framework`/`Uuid`), `BuiltinGeometry` (from `core/math` `GeometryGenerator`), `Material` (tagged `MaterialTechnique`s, `MaterialRenderState`, canonical `RgFieldType`-typed CPU properties and separate textures/samplers), and `MaterialInstance` (contiguous lazy-copy value overrides + sparse texture/sampler overrides, rejecting static shader-option overrides). `Aurora.Assets.Static` SHALL serialize versioned `ImageAssetData` (2D/2DArray/3D/Cube), `MeshAssetData` (geometry + material slots, no embedded Skin/Skeleton), `MaterialAssetData` (v4 with checked v3 alias migration), `MaterialInstanceAssetData`, `LodGroupAssetData`, and `Skin` — decoding into local candidates so version mismatches or malformed payloads fail cleanly without clobbering existing valid data — and `Aurora.Cook` (`AuroraCook.Static`, `AuroraProcedural.Static`) SHALL cook source meshes, `.skymesh` procedural recipes, `.skinrig` bindings, textures, and materials offline (publishing complete material slots and fallback dependencies) using `Aurora.Assets.Static` without linking `Aurora.Adaptor.Static`.

#### Scenario: Versioned asset load rejects malformed data without clobbering prior state

- **WHEN** `ImageAssetData::Load`, `MeshAssetData::Load`, `MaterialAssetData::Load`, or `LodGroupAssetData::Load` reads an unsupported version, oversized count, or non-finite threshold
- **THEN** the loader invalidates the archive with a diagnostic and preserves any pre-existing valid output object unmodified

#### Scenario: MaterialInstance sparse override isolates shared Material and validates against schema

- **WHEN** a `MaterialInstance` overrides a canonical property or texture while another instance shares the same `Material`, or attempts to override a Shader-local static option
- **THEN** valid overrides remain stored contiguously per instance without mutating the parent or sibling instances, and static option overrides are rejected explicitly before preparation

### Requirement: Three-Thread-Domain RenderThreadSystem & Event-Driven Coordinator Wakeup

`Aurora.Core.Static` SHALL provide `RenderThreadSystem` built on `sky::ThreadPool` separating frame-critical short-latency work (`RenderFramePool`, carrying per-worker `FrameWorkerContext` with decoupled double-buffered `PrepareArena[2]`) from long-latency throughput work (`RenderBackgroundPool`, carrying `BackgroundWorkerContext` for asynchronous CPU decoding, `MaterialParamBlob` packing, hot-reload preparation, and readback post-processing). `CoordinatorWakeup` SHALL accumulate `CoordinatorWakeBit` events atomically, sleep without busy polling (`0` wakeups while idle), and wake immediately on MPSC `AsyncCompletionQueue` publications. `ScenePrepareScheduler` SHALL support borrowing an external `ThreadPool` from `RenderThreadSystem::FramePool()` so the runtime does not spawn redundant private worker pools.

#### Scenario: Idle coordinator sleeps with zero wakeups and wakes immediately on background completion

- **WHEN** `RenderThreadSystem` has no in-flight work and a background job submitted to `RenderBackgroundPool` finishes and pushes a completion into `AsyncCompletionQueue`
- **THEN** `CoordinatorWakeup::Wait()` blocks without periodic polling until the completion sets `CoordinatorWakeBit::ASYNC_JOB_DONE`, wakes immediately, and drains the completed payload on the coordinator thread

#### Scenario: ScenePrepareScheduler shares RenderFramePool without spawning a private pool

- **WHEN** `ScenePrepareScheduler::Create` receives `RenderThreadSystem::FramePool()` in `ScenePrepareInit::externalPool`
- **THEN** parallel prepare chunks execute on `RenderFramePool` workers and complete deterministically without allocating a second worker pool

### Requirement: Multi-Threaded 6-SlotMap RenderResourceManager & Typed ISceneExtensionSnapshot

`Aurora.Renderer.Interface` SHALL define cross-DLL-safe `ISceneExtensionSnapshot` (identified by deterministic 64-bit compile-time `SceneExtensionTypeId` with zero `dynamic_cast`, carried optionally on `FrameExtensionPayload`) and 6 generation-qualified resource handles (`MeshResHandle`, `TextureResHandle`, `MaterialTemplateResHandle`, `MaterialInstanceResHandle`, `BufferResHandle`, `ImageResHandle`) with a thread-safe Host-side `ResourceHandleAllocator`. `Aurora.Core.Static` SHALL implement `RenderResourceManager` backed by 6 fixed-page `PagedSlotMap`s (1024 slots per page, never relocating existing slot addresses on growth), `IRenderBackend`, `RenderThreadSystem`, and `SerialRetirementQueue`:
- Built-in 1x1 fallback textures (`WHITE`, `BLACK`, `FLAT_NORMAL`, `ERROR_CHECKER`) SHALL be created at initialization and substituted whenever a texture is unloaded, loading, or failed without rejecting frames.
- `MaterialTemplateResource` (shared shader variant table and schema) and `MaterialInstanceResource` (referencing its template plus a pre-packed `MaterialParamBlob` built on `RenderBackgroundPool`) SHALL be stored separately.
- Background decode, `MaterialParamBlob` packing, and hot-reload preparation SHALL run concurrently on `RenderBackgroundPool`, while Coordinator merges completions, updates residency (`UNLOADED`/`LOADING_CPU`/`UPLOADING`/`PARTIAL_RESIDENT`/`RESIDENT`/`EVICTING`/`FAILED`), and enforces 3-tier budgets (`maxCpuDecodeBytes`, `maxUploadBytesPerFrame`/`maxInflightUploadBytes`, `maxGpuTextureBytes`/`maxGpuGeometryBytes`) with O(1) intrusive LRU eviction (`refCount == 0 && completedSerial >= pinnedUntilSerial`) strictly at frame boundaries so parallel `RenderFramePool` reads stay lock-free.
- Hot-reload SHALL atomically swap the underlying GPU handle on the existing logical handle, increment `bindingVersion`, retire the replaced GPU handle via `SerialRetirementQueue`, and preserve sibling resources and prior valid versions on failure.

#### Scenario: Multi-threaded decode, material packing, atomic hot-reload, and LRU eviction complete cleanly under MockRenderBackend

- **WHEN** Host threads allocate handles concurrently, `RenderBackgroundPool` decodes textures/meshes and packs `MaterialParamBlob`s in parallel, `RenderFramePool` concurrently inspects frozen slots, a resident texture hot-reloads to revision `R+1`, unreferenced textures exceed `maxGpuTextureBytes`, and `Shutdown()` runs after `CompleteUpTo`
- **THEN** `PagedSlotMap` addresses remain stable across multi-page growth, hot-reload preserves the logical `TextureResHandle` while retiring the prior `ImageHandle` only after `completedSerial >= retireAfterSerial`, failed hot-reload retains the prior valid GPU image, LRU eviction frees only unpinned zero-ref entries, and `MockRenderBackend::GetLiveResourceCounts()` returns zero live resources on shutdown

#### Scenario: Typed ISceneExtensionSnapshot dispatches safely across modules without dynamic_cast

- **WHEN** a `FrameExtensionPayload` carries a concrete `ISceneExtensionSnapshot` subclass and a consumer queries `FindExtensionSnapshot<T>` with both matching and mismatched snapshot types
- **THEN** the matching type returns a non-null `const T*` verified by 64-bit `SceneExtensionTypeId`, and mismatched types return `nullptr` cleanly without RTTI

### Requirement: O(N) Scene Freeze & Zero-Copy Deterministic Chunked PreparedScene

`CpuSceneStore::Freeze()` SHALL deduplicate `RenderSkinningData` and `RenderInstanceData` pointers in O(N) time while preserving deterministic order. `PreparedScene` SHALL collect parallel view mesh/light extraction outputs into typed per-chunk buckets without byte-stream `memcpy` serialization through `PrepareProducts`, merging strictly in ascending `chunkIndex` order before deterministic sorting.

#### Scenario: Large instanced/skinned scenes freeze in O(N) and prepare deterministically across chunks

- **WHEN** a scene with thousands of skinned and instanced entities freezes and executes chunked `ExtractViewMeshes` / `ExtractViewLights` across multiple `RenderFramePool` workers
- **THEN** `CpuSceneStore::Freeze()` deduplicates pointers in O(N) order and `CollectPreparedScene` produces identical sorted draw/light lists across serial and multi-worker chunked runs without byte-stream serialization round-trips

### Requirement: Modular RenderDeviceSession, FrameGraphSession & Event-Driven FrameOrchestrator

`Aurora.Core.Static` SHALL provide a single unified event-driven `FrameOrchestrator` driving `IRenderBackend`, `RenderThreadSystem`, `RenderResourceManager` (with `UnifiedGeometryPool` and `MaterialParamBuffer`), `RenderSceneStore`, `ScenePrepareScheduler` (borrowing `RenderFramePool`), `FrameComposer`, `FrameFeatureRegistry`, and `SerialRetirementQueue`. Legacy dual-track runtime classes (`RenderDeviceSession`, `FrameScheduler`, `CpuRenderCoordinator`, `RuntimeFrameOrchestrator`, `FrameGraphSession`, `ResourceCatalog`, `ResourceUploader`, `SceneGeometryCache`, and legacy `RuntimeShared.h` state) SHALL be removed. The single `FrameOrchestrator` SHALL:
- Support non-blocking cross-frame `Prepare(N+1) || Encode(N)` overlap with decoupled per-worker `PrepareArena[2]`, strict ascending-sequence submission to `IRenderBackend`, backpressure `BUSY` packet retention, `RequestCancelPrepare()`, zero-extent window skipping without blocking offscreen views/readbacks, async readback delivery, `DEVICE_LOST` terminal transition to `STOPPED`, and zero-leak shutdown.
- Sleep with zero periodic wakeups when idle (`CoordinatorWakeup`), waking immediately on incoming `FramePacket`s, `RenderBackgroundPool` completions, `RenderFramePool` encode completions, or OS-native `IRenderBackend` GPU completion wakeups.
- Drain completed coordinator receipts unconditionally in `IRenderer::PollEvents` before copying to caller buffers so partial event consumption cannot saturate `outstanding` and starve `TrySubmit`.

#### Scenario: Single unified FrameOrchestrator overlaps Prepare(N+1) with Encode(N), sleeps with zero idle wakeups, and drains PollEvents without starvation

- **WHEN** the production `IRenderer` runs on both `MockRenderBackend` and real GPU backends (`VulkanRenderBackend`/`D3D12RenderBackend`/`MetalRenderBackend`) under idle pauses, partial `PollEvents` consumption, backpressure (`BUSY`), overlapping `Prepare(N+1)` and `Encode(N)`, minimized zero-extent windows alongside offscreen readbacks, `RequestCancelPrepare()`, and `DEVICE_LOST` followed by `RequestShutdown()`
- **THEN** idle periods emit zero wakeups, partial `PollEvents` never starves `TrySubmit`, `BUSY` preserves caller `FramePacket` intact, frames submit in strict ascending sequence order, minimized windows do not block offscreen readbacks, `DEVICE_LOST` transitions cleanly to `STOPPED`, and shutdown leaves zero leaked backend handles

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

### Requirement: 4-Set scene binding contract and Android sampled-image budget
Aurora SHALL organize scene shader bindings into four non-colliding descriptor sets: Set 0 for frame/view-invariant read-only state (`GlobalBlock`, `SceneLightingPass`, `SceneEnvironmentPass`, and consumer `SceneGiPass`), Set 1 as an independent per-pass local binding space starting at binding 0, Set 2 for material parameters and textures, and Set 3 for per-draw/batch transforms including previous-frame skinning and instance transforms. Built-in scene material shaders SHALL stay within the Android Vulkan 1.1 minimum limit of 16 active sampled images per shader stage.

#### Scenario: Compact VCT volume and GI producer isolation satisfy the 16-texture budget
- **WHEN** `LitPbr.slang`, `Lit.slang`, `BuildingFacade.slang`, `Transparent.slang`, and `Water.slang` compile for SPIR-V, DXIL, and MSL
- **THEN** `SceneGiPass` exposes only consumer GI bindings (`gSceneGi`, `gGiIrradiance`, `gGiDistance`, `gGiVctVolume`, `gGiSampler`) in Set 0, with all 7 VCT hierarchy levels packed into the single `gGiVctVolume` atlas
- **AND** GI/VCT producer-only buffers and textures (`gGiNodes`, `gGiTriangles`, `gGiInstances`, `gGiRays`, `gVctSource`, `gVctTransforms`) live exclusively in `SceneGiTracePass` in Set 1
- **AND** every built-in material shader declares at most 16 active sampled images (with `LitPbr.slang` using 13).

#### Scenario: Independent per-pass Set 1 without OpaquePass fallback hacks
- **WHEN** transparent materials (`Transparent.slang`, `Water.slang`) and opaque materials (`Lit.slang`, `LitPbr.slang`) are bound by `DrawBindingContext`
- **THEN** `TransparentPass` binds at Set 1 bindings `0..3` without colliding with Set 0 lighting, environment, or GI resources
- **AND** `Transparent.slang` and `Water.slang` include `TransparentPass.slangh` directly rather than `OpaquePass.slangh`
- **AND** dead `ScenePass.h` / `ScenePass.slangh` is removed from Aurora shader exports.

#### Scenario: Previous-frame instance motion vectors for instanced TSAA draws
- **WHEN** an instanced draw updates its instance transforms across consecutive TSAA frames with matching instance count
- **THEN** `SceneTsaaRenderer` uploads and binds previous-frame instance transforms to Set 3 `gPreviousInstanceTransforms` (`PreviousInstanceBatch`)
- **AND** `Motion.slang` (`INSTANCED` variant) computes `oldWorld` using `gPreviousInstanceTransforms` without invalidating temporal motion.

### Requirement: Pipeline-owned SceneMedium and Core decoupling
Aurora SHALL own `SceneMedium`, `SceneMediumLayout`, and `ISceneMediumProvider` inside `Aurora.Pipeline.Static` rather than `Aurora.Core.Static` / `Aurora.Renderer.Interface`, sharing per-view medium data, LUT handles, and shadow cascade plans through `SceneBlackboard`.

#### Scenario: Aurora Core compiles without SceneMedium coupling
- **WHEN** `Aurora.Renderer.Interface` and `Aurora.Core.Static` are built
- **THEN** neither `IRenderFeature.h` nor `IRenderStageContributor.h` includes `SceneMedium.h` or declares `DescribeMedium`
- **AND** `SceneRenderPipeline` queries `ISceneMediumProvider` via zero-RTTI `ISceneRenderExtension::QueryExtensionInterface` and publishes resolved medium data and LUT handles on `SceneBlackboard` for Weather, Terrain, Vegetation, and Particle contributors.

### Requirement: Multi-stage external contributors with zero-copy snapshots and idempotent imports

Terrain, Vegetation, Weather, Particle, UI (`RenderUiSnapshot`), View (`SceneViewSnapshot`), PostProcess (`ScenePostProcessSnapshot`), and Highlight (`SceneHighlightSnapshot`) render features SHALL pass immutable typed zero-copy `std::shared_ptr<const T : ISceneExtensionSnapshot>` payloads with zero per-frame `FrameExtensionPayload::bytes` serialization/deserialization and SHALL use idempotent handle-based `ImportBuffer` / `ImportPersistentImage` without manual `cachedGraphId` or dummy-upload probes. `DecodeTerrainRenderPayload` and `DecodeVegetationRenderPayload` SHALL return non-owning `const T*` pointers (zero deep copy of height/splat/vegetation arrays), omit redundant idle heartbeat snapshots, and process `pendingRemoved` even when `resident.empty()` so unloading the final tile/cell releases its GPU buffers/atlases cleanly. `ParticleRenderSource` SHALL clear `meshCache` before building session additions (fixing the frame-1 wipe bug) and extract emitter meshes via `RenderMesh::SubscribeCpuGeometry` shared by `shared_ptr` without triggering unrelated material/shader compilation.

#### Scenario: Zero-copy extension snapshots, final-tile cleanup, and Particle frame-1 mesh cache work without leaks or redundant copies

- **WHEN** UI, View, PostProcess, Highlight, Terrain, Vegetation, Weather, and Particle publish extension snapshots across frames, Terrain/Vegetation unload their final resident tile/cell (`resident.empty() && !pendingRemoved.empty()`), and `ParticleRenderSource` starts a new session with mesh emitters
- **THEN** zero per-frame byte serialization occurs for UI/View/Post/Highlight, Terrain/Vegetation decoders return `const T*` with zero array deep copies and free the final unloaded tile/cell's GPU resources, and `ParticleRenderSource` preserves frame-1 emitter meshes without redundant mesh copies or unrelated shader compiles

### Requirement: Dynamic cross-DLL RenderContributorRegistry

Aurora SHALL allocate external render contributor `RenderFeatureId` slots dynamically via a cross-DLL `Singleton<RenderContributorRegistry>` owned by `Aurora.Core.Static` (L2, zero `Framework` dependency) starting at `BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR`, reserving `BuiltinRenderFeatureIndex` exclusively for built-in host scene/UI slots without hardcoding plugin indices (`PARTICLE`, `WEATHER`, `TERRAIN`, `VEGETATION`).

#### Scenario: External render modules acquire collision-free dynamic feature IDs with monotonic restart generations without linking Adaptor

- **WHEN** `Weather.Render`, `Particle.Render`, `Terrain.AuroraRender`, and `Vegetation.AuroraRender` initialize across DLL boundaries using L2 `RenderContributorRegistry` and a module shuts down and re-initializes
- **THEN** each contributor receives a distinct index `>= BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR` on first acquisition without linking `Aurora.Adaptor.Static` or `Framework`
- **AND** re-acquiring the same contributor key preserves its slot index while strictly incrementing `generation` so `IRenderer` retirement semantics stay valid

### Requirement: Shared RenderHostDriver and unified ISceneProducer

`Aurora.Adaptor.Static` SHALL provide `RenderHostDriver` to unify frame packet timing (sanitized delta clamping/accumulation without drift under backpressure), monotonic sequence allocation, optional in-flight packet pacing, development shader cache lifecycle, scene light-input extraction, per-scene `SceneExtensionRetirementQueue` draining, and `SceneRenderExtensionSourceRegistry` dispatch across both runtime (`AuroraModule`) and editor (`EditorRenderer`) hosts. Runtime scene production SHALL expose a single unified `ISceneProducer` / `ISceneProducerHost` contract (`SceneProducerContext` carrying `SceneId`, `ViewId`, `ViewportId`, `Extent2D`, and `RendererInfo`) instead of parallel `ILauncherSceneSession` and `IRuntimeSceneSource` interfaces.

#### Scenario: Runtime and editor hosts drive packets, shader cache, and extension retirements through RenderHostDriver

- **WHEN** `AuroraModule` or `EditorRenderer` ticks across backpressure (`BUSY`), processes `FrameCompleted` receipts, and drains queued extension retirements
- **THEN** sanitized delta time accumulates losslessly without drift, retirements for the host's scene feature are drained into `FramePacket::featureCommands` without dropping sibling scenes' retirements, and explicit `RegisterSceneProducer` sessions take priority over `Interface<ISceneProducer>` and default `IGameWorld` producers.

### Requirement: Editor-owned UiRenderFeature, EditorSceneGeometryTracker, shared SceneAssetSource, and collision-free SceneOverlayRegistry

Editor-only rendering facilities (`UiRenderFeature` and CPU picking/highlight `EditorSceneGeometryTracker` / `SceneGeometrySnapshot`) SHALL reside in `engine/sandbox/render` (`EditorRender`) rather than runtime `Aurora.Adaptor.Static`. `EditorRenderer` SHALL share a single `AssetResourceFeeder` across its main viewport and all `EditorPreviewSessions` (with studio preview props owned as persistent actors in the preview `World`, zero per-frame `extraActors` full-world sync) and SHALL subscribe CPU geometry on demand via `RenderMesh::SubscribeCpuGeometry` for `CpuViewportPicker`. `RenderSceneBridge` and `SceneOverlayRegistry` SHALL share a dense L2 `SceneEntityIdAllocator` per `SceneId`, and `SceneOverlayRegistry` SHALL recycle released `RenderEntityId`s back to `SceneEntityIdAllocator` upon entity destruction.

#### Scenario: Large scene (>8192 entities), preview viewports, and recycled scene overlays coexist with zero entity-ID collision or leaks

- **WHEN** a scene bridged by `RenderSceneBridge` contains more than 8,192 live render entities alongside `SceneOverlayRegistry` overlays that create and destroy entities repeatedly while `EditorPreviewSessions` ticks alongside the main viewport
- **THEN** every bridge entity and overlay entity receives a unique dense `RenderEntityId` with zero collisions, destroyed overlay IDs recycle back to `SceneEntityIdAllocator`, `EditorPreviewSessions` performs zero per-frame full-world resync, and `EditorSceneGeometryTracker` subscribes/unsubscribes CPU picking geometry cleanly via `RenderMesh::SubscribeCpuGeometry`

### Requirement: UnifiedGeometryPool Large-Page Static Mesh Sub-Allocation

`Aurora.Core.Static` SHALL provide `UnifiedGeometryPool`, a coalescing free-list sub-allocator over large GPU vertex and index buffer pages (`VERTEX|STORAGE|TRANSFER_DST` and `INDEX|STORAGE|TRANSFER_DST`), integrated into `RenderResourceManager`. Static meshes fitting within configured page sizes SHALL sub-allocate aligned ranges (`vertexAlignment = 16`, `indexAlignment = 4`) from shared GPU buffer pages and upload directly to their sub-allocated offsets, while oversized meshes exceeding page size SHALL transparently fall back to dedicated `BufferHandle` allocations. Freed sub-allocations from hot-reload, LRU eviction, or mesh destruction SHALL be deferred through `SerialRetirementQueue` until `completedSerial >= retireAfterSerial` before coalescing back into the page free-list, preventing in-flight GPU draws from racing with reused byte ranges. `MeshResourceSlot` SHALL expose exact `(vertexBuffer, vertexBufferOffset, vertexBufferSize)` and `(indexBuffer, indexBufferOffset, indexBufferSize)`, and `RenderResourceTelemetry` SHALL report page counts, pool capacity bytes, and pool used bytes with zero GPU buffer leaks on `Shutdown()`.

#### Scenario: Multiple static meshes share large vertex/index pages with deferred serial retirement and coalesced reuse

- **WHEN** `RenderResourceManager` loads dozens of static meshes, hot-reloads an active mesh while GPU work is pinned, evicts unreferenced meshes under geometry budget pressure, loads an oversized mesh larger than `vertexPageBytes`, and shuts down
- **THEN** normal meshes share pooled vertex/index page `BufferHandle`s at disjoint aligned offsets with bit-exact uploaded bytes, hot-reloaded old byte ranges remain unallocated until `completedSerial >= retireAfterSerial`, evicted ranges coalesce for subsequent allocations, the oversized mesh uses a dedicated overflow buffer cleanly, and `Shutdown()` releases every GPU buffer with zero leaks

### Requirement: L0 MeshBuilder & Typed CPU Geometry Packaging

`Aurora.ResourceData.Static` (L0, zero GPU and zero `Framework` dependencies) SHALL provide `MeshGeometryData` and a chainable `MeshBuilder` (`SetPositions`, `SetNormals`, `SetTangents`, `SetUV0..3`, `SetColors`, `SetSkinWeights`, `SetIndices`, `AddSubMesh`, `AddLod`, `Build()`, plus `MeshBuilder::FromStreams` accepting `core/math/GeometryGenerator` outputs). `MeshBuilder::Build()` SHALL deterministically compute `VertexSemanticMask`, enforce 4-byte attribute alignment and 16-byte vertex-stream padding where required, select `U16` vs `U32` index storage cleanly when index ranges fit, validate non-empty finite positions, matching attribute vertex counts, and valid submesh/LOD index ranges, and compute tight local `AABB` bounds, returning `std::variant<FrameError, MeshGeometryData>` without throwing.

#### Scenario: MeshBuilder packages GeometryGenerator and custom procedural geometry with deterministic layout and strict validation

- **WHEN** callers build geometry via `MeshBuilder::FromStreams(GenerateSphere(...))` and chainable `MeshBuilder` calls, versus passing mismatched attribute counts, NaN positions, or out-of-bounds submesh index ranges
- **THEN** valid builds emit deterministic 4-byte-aligned interleaved vertex/index bytes, accurate `VertexSemanticMask`, submesh/LOD descriptors, and tight `AABB` bounds, while invalid inputs fail explicitly with `FrameError` without mutating caller state

### Requirement: L2 Thin OOP/RAII Resource Proxies & Safe Weak-Host Lifecycle

`Aurora.Core.Static` (L2, zero `Framework` dependencies) SHALL provide `RenderResourceHost` and thin value-handle OOP/RAII resource proxies (`RenderMesh`, `RenderTexture`, `RenderMaterial`, `RenderMaterialInstance` — each holding `{ResourceHandle<Tag>, std::weak_ptr<RenderResourceHost>}` with zero `Device*` and zero synchronous GPU blocking). Proxy constructors/factory methods SHALL allocate handles via `RenderResourceHandlePool` and enqueue lightweight `ResourceOp`s (load spec, procedural mesh update `RenderMesh::Update`, dirty sub-rectangle texture update `RenderTexture::UpdateSubRegion`, material parameter/texture override `RenderMaterialInstance::SetFloat`/`SetVector`/`SetInt`/`SetMatrix`/`SetTexture`/`ResetOverride`, CPU geometry subscription `RenderMesh::SubscribeCpuGeometry`/`UnsubscribeCpuGeometry`, and `ResourceReleaseOp`) into a mutex-protected pending queue automatically drained by `IRenderer::TrySubmit`. Proxy destructors on any thread SHALL lock `weak_ptr<RenderResourceHost>` safely (becoming a guaranteed no-op if the `IRenderer` has shut down or hit `DEVICE_LOST`), decrement `hostRefCount`, and enqueue `ResourceReleaseOp` only when `hostRefCount` reaches zero. `RenderResourceManager` SHALL release uploaded CPU mesh bytes immediately by default and retain compact `CpuPickableGeometry` (positions, indices, submesh ranges, bounds) solely while `SubscribeCpuGeometry` refcount is nonzero.

#### Scenario: Cross-thread proxy destruction, renderer teardown, dirty subrect update, and refcounted CPU geometry stay UAF-free

- **WHEN** `RenderMesh`, `RenderTexture`, `RenderMaterial`, and `RenderMaterialInstance` proxies are shared across threads, updated via `UpdateSubRegion`, subscribed/unsubscribed via `SubscribeCpuGeometry`, or destroyed after `IRenderer::RequestShutdown()` / `DEVICE_LOST`
- **THEN** normal last-proxy destruction enqueues exactly one `ResourceReleaseOp` drained by `TrySubmit`, post-shutdown or post-`DEVICE_LOST` destruction safely no-ops without UAF, `UpdateSubRegion` uploads only the specified dirty rectangle without copying full texture storage, and `CpuPickableGeometry` is allocated only while subscription count > 0 and freed when unsubscribed

### Requirement: First-Class MaterialTemplate/MaterialInstance Split, MaterialBinder, Persistent MaterialParamBuffer & MaterialBindingCache

`Aurora.ResourceData.Static` SHALL extend `MaterialSchema` with `MaterialSet2Layout` (`layoutFingerprint`, `uniformBinding`, `uniformByteSize`, sorted `MaterialFieldLayout[]` with exact `byteOffset`/`byteSize`/`arrayCount`, `MaterialTextureSlotDesc[]`, and `MaterialSamplerSlotDesc[]`). `Aurora.Renderer.Interface` SHALL extend `MaterialParamBlob` with `layoutFingerprint`, independent `samplers[]` (`MaterialParamSamplerBinding{binding, SamplerHandle, bindlessUniformOffset}`), and `bindlessUniformOffset` on `MaterialParamTextureBinding`. `Aurora.Core.Static` SHALL implement:
- Separate `MaterialTemplateSlot` (shared `MaterialSchema`, `MaterialSet2Layout`, `defaultBlob`, per-tag techniques with render state and `usesBindless`, `placeholderShader`, and shared `(tag, pipelineVariantHash, vertexMask, skinned)` shader variant table) and `MaterialInstanceSlot` (referencing `templateHandle`, `MaterialParamBlob`, pre-extracted `SceneSurfaceFacts` including `cull`, `alphaMode`, `opaquePickable`, `giDiffuse`, and `giEmissive`, and a 256-byte-aligned persistent GPU `MaterialParamBuffer` slice `(paramBuffer, paramOffset, paramSize)`). Bare `Asset<Material>` references SHALL resolve to their template's canonical default `MaterialInstanceResHandle` so all pipeline stages consume `MaterialInstanceResHandle` uniformly.
- `MaterialBinder` executing once at load or live override time (never per draw per frame): copies template `defaultBlob`, writes overrides directly by `MaterialFieldLayout::byteOffset`, validates types/options/fingerprints once, extracts `SceneSurfaceFacts` without hardcoding shader paths (eliminating `ResolveSceneGiDiffuse` `Lit.slang` lookup), and uploads only the dirty 256B-aligned slice into `MaterialParamBuffer` (0 bytes uploaded per frame for static materials).
- Bindless in-place index patching: when a texture transitions residency or hot-reloads to a new `BindlessHandle`, Coordinator updates subscribed `MaterialInstanceSlot` slices in `MaterialParamBuffer` at `bindlessUniformOffset` and increments `bindingVersion`.
- `Aurora.Pipeline.Static` `MaterialBindingCache[(ShaderHandle, MaterialInstanceResHandle)]` caching immutable Set-2 `FrameBindingGroup`s across stages (DepthPrepass, Shadow, Opaque, Transparent, Motion, Highlight, Decal) and frames keyed by `(instVer, tplVer, texVerHash)`, filtering bindings to the target shader's active Set-2 reflection slots (natively handling Shadow/Motion stripped textures and leaving `draw.groups[2]` empty for zero-Set-2 `placeholderShader` or Bindless shaders). Legacy `PreparedRaster`, `SceneMaterialSchemaRef`, `BindSceneMaterial`, `FrameComposer::parameterGroups`, and Set-2 `ShaderParameterTransaction` hot paths SHALL be removed.

#### Scenario: Shared MaterialTemplate, sparse live overrides, active-slot filtering, and Bindless patching work across all render stages

- **WHEN** multiple `MaterialInstance`s share one `MaterialTemplate`, one instance mutates a float/texture via `RenderMaterialInstance::SetFloat`/`SetTexture`, draws execute across Shadow (stripped normal/ORM slots), Motion, Opaque, Transparent, and `placeholderShader` (zero Set-2 slots), and a referenced texture hot-reloads
- **THEN** shader variants compile and live once on the template, static sibling instances upload 0 bytes per frame, only the mutated instance updates its 256B `MaterialParamBuffer` slice and `bindingVersion`, `MaterialBindingCache` filters active Set-2 slots without `ValidateRasterBindings` failures on stripped/placeholder shaders, Bindless shaders leave Set 2 empty with patched `BindlessHandle` indices, and GI diffuse/emissive read directly from pre-extracted `SceneSurfaceFacts`

### Requirement: Single-Pass Arena PreparedDrawItem, Unified Set-3 Object SSBO & 16B PushConstants

`ScenePrepareScheduler` SHALL execute a single lock-free parallel pass on `RenderFramePool` inside `RenderResourceManager::BeginPrepareReadScope()` reading `RenderSceneStore` and `PagedSlotMap` slots in O(1), applying frustum/distance culling and unified FOV-aware LOD selection (unifying `LodGroupComponent` and `MeshAssetData::extraLods` via `LodGroup::CalculateScreenSize`), caching vertex-attribute matching per `(MeshResHandle, ShaderHandle)` persistently, and emitting compact 48-byte POD `PreparedDrawItem` records into per-worker double-buffered `FrameGraphArena[parity]` slices merged deterministically in ascending `chunkIndex` order (eliminating `PreparedRasterIndex` and per-view repeated `ResolveDraws`). All raster stages (`Opaque`, `Shadow`, `DepthPrepass`, `Motion`, `Transparent`, `Highlight`, `Decal`) SHALL share a single `SceneDynamicBatchUploader` writing once per frame into `IRenderBackend::AllocateFrameUpload` (`gSceneObjects[]`, `gSkinPalettes[]`, `gPrevSkinPalettes[]`, `gInstanceMatrices[]`, `gPrevInstanceMatrices[]`), binding Set 3 ONCE per pass as a single `FrameBindingGroup` (zero per-draw UBO/group heap allocations), and passing a 16-byte `FramePushConstants` payload (`{objectIndex, materialParamOffset, auxOffset, flags}`) per direct or instanced draw so `SV_InstanceID` remains strictly 0-based for `InstancedStaticMeshComponent` across SPIR-V, DXIL, and MSL. Built-in scene shaders SHALL stay strictly within Android Vulkan 1.1 limits (`<= 3` VS SSBOs with skinning and instancing mutually exclusive, `<= 3` FS SSBOs, and `<= 16` SampledImages per stage).

#### Scenario: Direct, instanced, and skinned draws execute across Opaque, Shadow, Motion, and Highlight with single Set-3 bind and 16B push constants

- **WHEN** a scene containing static, instanced (`InstancedStaticMeshComponent`), skinned (`SkeletalMeshComponent`), and LOD-chained entities renders across DepthPrepass, Shadow, Opaque, Motion, and Highlight passes
- **THEN** `ScenePrepareScheduler` prepares the view in one lock-free pass emitting 48-byte POD `PreparedDrawItem[]` records into `FrameGraphArena`, `SceneDynamicBatchUploader` uploads object/skin/instance buffers once per frame into `FrameUploadArena`, each pass binds Set 3 once and indexes `gSceneObjects[push.objectIndex]` via 16-byte `FramePushConstants` without `firstInstance` divergence across Vulkan/DX12/Metal, and every built-in shader satisfies the Vulkan 1.1 `<= 4` SSBO and `<= 16` SampledImage limits

