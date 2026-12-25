## ADDED Requirements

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
