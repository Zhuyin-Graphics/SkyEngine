# aurora-renderer Specification

## Purpose

Define SkyEngine's Aurora foundation renderer architecture (`engine/aurora/{core,pipeline,adaptor,runtime,cook,editor}` and `assets/shaders/`, with zero `plugins/aurora` business plugin), split persistent/runtime reflection ownership, coordinator/worker Render ECS and one-way `RenderSceneBridge`, Animation-decoupled skeletal rendering (`ISkeletalRigSource`/`ISkeletalPoseSource`), ordered scene render stages with `ISceneRenderExtension` (lighting, shadows, GI, TSAA, Bloom, Refraction, and analytic Weather medium integration), and versioned runtime/cooked mesh, material, texture, LOD, and skin resources.
## Requirements
### Requirement: Aurora Foundation Layering & Split Persistent/Runtime Metadata Ownership

Aurora SHALL reside strictly as an engine foundation under `engine/aurora` (never `plugins/aurora`) with strict one-way target boundaries verified at CMake configure time: `Aurora.Renderer.Interface` (headers only, linking no implementations), `Aurora.ResourceData.Static` (pure CPU resource data and scene view/post-process settings validators — zero runtime/RHI backend dependencies), `Aurora.Core.Static` (foundation renderer, coordinator, FrameGraph, resources, `GlobalVariantLayout`, and `ShaderVariantAssembler` — zero `Framework`, `Pipeline`, `Animation`, or plugin dependencies), `Aurora.Pipeline.Static` (scene passes, lighting, GI, TSAA, bloom, transparent/refraction — zero `Framework` or `Adaptor` dependencies), `Aurora.Assets.Static` (sole compilation owner of persistent asset/component schemas, codecs, pure material definitions, and handlers — linking only `Aurora.ResourceData.Static`, `Aurora.RHI.Data.Static`, `Framework`, and `Core` with zero `Aurora.Core.Static`, `Adaptor`, `Pipeline`, `Cook`, `Editor`, or concrete RHI backend dependencies), `Aurora.Adaptor.Static` (`RendererHost`, `RenderHostDriver`, `ISceneProducer`, `RenderContributorRegistry`, `SceneEntityIdAllocator`, `RenderSceneBridge`, `RenderSceneProxy`, `SceneAssetSource`, and World components — non-`IModule`, zero `Runtime` or editor UI/picking snapshot ownership), `ShaderCookTool` (linking `Aurora.ShaderCompiler.Static`, `Aurora.Core.Static`, and `Core` with zero `Aurora.Pipeline.Static` dependency), `Aurora.Cook` (`AuroraCook.Static`, `AuroraProcedural.Static`), and `Aurora.Render.Editor` (editor views, domain edit policy, and `Aurora.Editor.Mcp.Static` — zero `EditorShell` dependency). Plugin render adaptors (`Terrain.Adaptor`, `Vegetation.Adaptor`) SHALL NOT link `Aurora.ShaderCompiler.Static` or `Aurora.Pipeline.Static` directly when consuming only core/adaptor render contracts, and `JoltPhysics.Render.Static` SHALL link `Aurora.Assets.Static` rather than `Aurora.Adaptor.Static`. Reflection SHALL have two distinct non-idempotent single-registration owners without `Once`/`once_flag` guards: `Aurora.Metadata` registering persistent asset/data schemas and handlers for offline Cook and runtime, and `Aurora.Render` registering runtime component metadata, creators, and the process-wide `IRendererProvider` session (while defining DLL code remains process-resident).

#### Scenario: Offline World cook, Jolt collision conversion, and ShaderCookTool execute without heavy runtime links

- **WHEN** `AssetTool` loads `Content.Builder.Module`, `Aurora.Metadata`, and `Aurora.Cook`, `JoltPhysics.Render.Static` converts Aurora meshes for physics, or `ShaderCookTool` cooks shaders offline
- **THEN** persistent component schemas, asset codecs, and pure scene settings validators resolve from `Aurora.Assets.Static` / `Aurora.ResourceData.Static` without pulling `Aurora.Core.Static` into `Aurora.Assets.Static` or pulling `Aurora.Adaptor.Static` into `JoltPhysics.Render.Static`

#### Scenario: Duplicate reflection owner or forbidden layering dependency is rejected

- **WHEN** a second module attempts to register an Aurora type UUID/name, or `Aurora.Core.Static`, `Aurora.Assets.Static`, `JoltPhysics.Render.Static`, `ShaderCookTool`, `Terrain.Adaptor`, or `Vegetation.Adaptor` introduces a forbidden link dependency
- **THEN** strict reflection registration fails on the duplicate owner and CMake target/source-ownership verification rejects the boundary violation

### Requirement: Render ECS, Coordinator/Worker Pipeline & One-Way RenderSceneBridge

Hosts SHALL obtain the single shared `IRenderer` / `Device` per process via `IRendererProvider` / `RendererHost`, interacting solely through owned, sequenced `FramePacket`s (`TrySubmit` returning `Accepted`/`Busy`/`Rejected` without mutating or losing commands on `Busy`). The dedicated coordinator thread SHALL own persistent Render ECS state with generation-qualified `Scene`/`Entity`/`View`/`Viewport` IDs, orthogonal source components (`RenderTransform`, `RenderVisibility`, `RenderMesh`, `RenderSkinning`, `RenderLight`, `SkinnedMesh`), and derived pools (`PreparedMesh`, `PreparedLight`), applying pre-validated component-level deltas before freezing immutable slices for adaptive chunked parallel `ScenePrepareScheduler` execution (`ResolveDefaultRendererWorkers` defaults + `--aurora-prepare-workers`/`--aurora-encode-workers`/`--aurora-transient-aliasing` CLI overrides, wakeup-driven backpressure, and `FrameCompleted` CPU/GPU/memory `FrameGraphTelemetry` with runtime `SetGpuProfilingEnabled`/`SetTransientAliasingMode`). `ResourceCatalog` and chunked `ResourceUploader` SHALL enforce exact-version residency (`Resident`/`InGraph`/`Unavailable`, `AdoptResident` only after verified upload receipts and GPU completion, verifying multi-frame image upload prefixes using format block dimensions for both uncompressed and compressed BC5/BC7/ASTC formats), `FrameComposer` SHALL sub-allocate dynamic uploads from shared coalesced transient pages and deduplicate native samplers per device epoch, `SceneExtensionRetirementQueue` SHALL selectively drain retirements per target `RenderFeatureId` in both runtime (`AuroraModule::Pump`) and editor (`EditorRendererWindows`) hosts without dropping sibling scene retirements, and `RenderSceneBridge` + `RenderSceneProxy` SHALL one-way sync `StaticMeshComponent` (with optional slot-0 material override), `SkeletalMeshComponent`, `LodGroupComponent`, `CameraComponent`, `DirectLightComponent`/`PointLightComponent`/`SpotLightComponent`, and `EnvironmentComponent` incrementally without write-back while `SceneAssetSource::Refresh` incrementally evicts only changed product UUIDs via `AssetManager::ConsumeProductChanges`.

#### Scenario: Incremental transform/light update and targeted product hot-reload preserve untouched caches

- **WHEN** a bridged static-mesh Actor updates only its world transform while an unrelated asset product is republished in `AssetManager`
- **THEN** `RenderSceneBridge` emits only `SetRenderTransform` (invalidating only `PreparedMesh` without re-uploading geometry or touching `PreparedLight`), and `SceneAssetSource::Refresh` evicts only the affected asset and dependent material/skeletal tuples while in-flight frames pin their exact prior versions

#### Scenario: Multi-frame compressed texture upload and runtime extension retirement complete cleanly

- **WHEN** `ResourceUploader` uploads a multi-chunk BC7/BC5/ASTC texture across multiple frames and an unloaded scene extension enqueues a retirement for `RUNTIME_SCENE_FEATURE_ID` alongside a retirement for an editor scene
- **THEN** `ResourceUploader::Verify` accepts the block-aligned partial prefix across chunks without rejecting compressed formats, and `AuroraModule::Pump` drains and submits only the runtime scene's retirement while leaving sibling scene retirements intact

#### Scenario: Multi-camera same-scene rendering and UI offscreen composition share one Frame RDG

- **WHEN** two independent `View`s observe the same `Scene` at different extents/cameras and a main window UI snapshot samples both offscreen `ViewOutput`s
- **THEN** `ScenePrepareScheduler` prepares the scene once, each `View` extracts independent visibility/LOD/constants, `FrameComposer` composes scene passes and UI sampling in one `FrozenFrameGraph` sharing the single `DeviceFrameContext`, and unavailable/zero-extent windows skip acquire without blocking offscreen or upload work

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

`Aurora.Core.Static` SHALL decompose runtime rendering into focused single-responsibility modules rather than a monolithic `RendererRuntime.cpp`:
- `RenderDeviceSession` SHALL own the native GPU device session, `DeviceFrameContext`, `FrameScheduler`, `FrameSamplerCache`, runtime `Output` / SwapChain lifecycle, and atomic `gpuProfiling` / `transientAliasingMode` switches.
- `FrameGraphSession` SHALL own per-frame graph construction (`PrepareFrameFeatures`, `PrepareGraphResources`, `AcquireFrameOutputs`, resource/output imports, feature pass building, readback attachment, and dispatch), backed by O(1) hash-indexed idempotent `FrameGraphBuilder::Import`.
- `FrameOrchestrator` SHALL provide:
  1. `RuntimeFrameOrchestrator` (coordinating `RenderDeviceSession`, `FrameGraphSession`, `SerialRetirementQueue`, strict FIFO submission order, `HasInFlightWork()` idle reporting so `CpuRenderCoordinator` sleeps with zero idle wakeups via `FramePacketQueue::WaitPopOrWake()`, and event-driven shutdown draining).
  2. `BackendFrameOrchestrator` (an event-driven `IRenderBackend` Reactor over `RenderThreadSystem`, `RenderResourceManager`, `CpuSceneStore`, `ScenePrepareScheduler` borrowing `RenderFramePool`, and `SerialRetirementQueue` supporting non-blocking `Prepare(N+1) || Encode(N)` overlap with decoupled `PrepareArena[2]`, strict ascending-sequence submission, backpressure `BUSY` packet retention, `RequestCancelPrepare()`, zero-extent window skipping without blocking offscreen views/readbacks, async readback delivery, `DEVICE_LOST` state transitions, and zero-leak shutdown).
- `RuntimeRenderer::PollEvents` SHALL drain completed coordinator receipts unconditionally before copying to caller buffers so partial event consumption cannot saturate `outstanding` and starve `TrySubmit`.

#### Scenario: Idle coordinator sleeps with zero wakeups and PollEvents never starves TrySubmit

- **WHEN** a renderer has no in-flight frames or uploads and the host pauses submissions, or when the host polls only one event per call while multiple packets complete
- **THEN** the idle coordinator blocks indefinitely on `WaitPopOrWake()` with zero periodic wakeups, and partial `PollEvents` calls still drain coordinator receipts so subsequent `TrySubmit` calls do not stall with `BUSY`

#### Scenario: BackendFrameOrchestrator overlaps Prepare(N+1) with Encode(N) and handles backpressure, resize, readback, cancel, and DeviceLost deterministically

- **WHEN** `BackendFrameOrchestrator` executes on `MockRenderBackend` under concurrent submissions with backpressure, overlapping `Prepare(N+1)` and `Encode(N)`, a zero-extent minimized window alongside an active offscreen readback viewport, `RequestCancelPrepare()`, and an injected `DEVICE_LOST` followed by `RequestShutdown()`
- **THEN** `BUSY` preserves the caller's `FramePacket` intact, frames submit to `IRenderBackend` in strict ascending sequence order, minimized windows do not block offscreen readbacks, `DEVICE_LOST` transitions cleanly to `STOPPED`, and `MockRenderBackend::GetLiveResourceCounts()` reports zero leaked handles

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
Terrain, Vegetation, Weather, and Particle render features SHALL implement `IRenderStageContributor` with typed zero-copy `ISceneExtensionSnapshot` payloads (preserving wire-format fallback) and idempotent `ImportBuffer` / `ImportPersistentImage` without manual `cachedGraphId` or dummy-upload probes.

#### Scenario: Terrain and Vegetation participate in compute, CSM shadow, and opaque stages
- **WHEN** Terrain and Vegetation contributors execute inside `SceneRenderPipeline`
- **THEN** both prepare persistent buffers/atlases and run culling in `RenderStage::PRE_VIEW_COMPUTE`, cast shadows into the active CSM `shadowAtlas` via their `FSDepth` shaders in `RenderStage::SHADOW`, and render opaque geometry in `RenderStage::OPAQUE` before decals, GTAO, sky/medium, and transparent stages
- **AND** `engine/templates/game/configs/modules_game.json` registers the Terrain and Vegetation render modules.

#### Scenario: Weather and Particle preserve TSAA reactive ordering without graph-ID probes
- **WHEN** Weather (`SKY_AND_MEDIUM`) and Particle (`PRE_VIEW_COMPUTE | TRANSPARENT`) execute with or without TSAA
- **THEN** `GpuParticleSimulator` runs batched compute simulation in `PRE_VIEW_COMPUTE` keyed on `packetSequence` without issuing an unconditional dummy `context.Upload()` probe or caching `cachedGraphId`
- **AND** `EnvironmentRenderFeature` prepares its reactive shader without scanning foreign payloads' `conservativeRasterVisibility`
- **AND** reactive transparent contributors execute before `TsaaStage::Resolve` so particle color and reactive masks participate accurately in temporal resolve and history rejection.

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

### Requirement: UnifiedGeometryPool Large-Page Static Mesh Sub-Allocation

`Aurora.Core.Static` SHALL provide `UnifiedGeometryPool`, a coalescing free-list sub-allocator over large GPU vertex and index buffer pages (`VERTEX|STORAGE|TRANSFER_DST` and `INDEX|STORAGE|TRANSFER_DST`), integrated into `RenderResourceManager`. Static meshes fitting within configured page sizes SHALL sub-allocate aligned ranges (`vertexAlignment = 16`, `indexAlignment = 4`) from shared GPU buffer pages and upload directly to their sub-allocated offsets, while oversized meshes exceeding page size SHALL transparently fall back to dedicated `BufferHandle` allocations. Freed sub-allocations from hot-reload, LRU eviction, or mesh destruction SHALL be deferred through `SerialRetirementQueue` until `completedSerial >= retireAfterSerial` before coalescing back into the page free-list, preventing in-flight GPU draws from racing with reused byte ranges. `MeshResourceSlot` SHALL expose exact `(vertexBuffer, vertexBufferOffset, vertexBufferSize)` and `(indexBuffer, indexBufferOffset, indexBufferSize)`, and `RenderResourceTelemetry` SHALL report page counts, pool capacity bytes, and pool used bytes with zero GPU buffer leaks on `Shutdown()`.

#### Scenario: Multiple static meshes share large vertex/index pages with deferred serial retirement and coalesced reuse

- **WHEN** `RenderResourceManager` loads dozens of static meshes, hot-reloads an active mesh while GPU work is pinned, evicts unreferenced meshes under geometry budget pressure, loads an oversized mesh larger than `vertexPageBytes`, and shuts down
- **THEN** normal meshes share pooled vertex/index page `BufferHandle`s at disjoint aligned offsets with bit-exact uploaded bytes, hot-reloaded old byte ranges remain unallocated until `completedSerial >= retireAfterSerial`, evicted ranges coalesce for subsequent allocations, the oversized mesh uses a dedicated overflow buffer cleanly, and `Shutdown()` releases every GPU buffer with zero leaks

